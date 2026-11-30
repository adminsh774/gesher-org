/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import com.gesher.net.MdnsMessage;
import com.gesher.net.WindowsNsd;
import com.gesher.net.WindowsNsdRegistration;
import com.gesher.net.WindowsNsdResolver;

import java.io.ByteArrayOutputStream;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicLong;
import java.util.function.BooleanSupplier;

/**
 * Production mDNS codec, resolver worker and registration worker over explicit
 * native-boundary fixtures. Packets are built here independently of MdnsMessage.
 * No result is Windows networking; the Windows gate is NsdLoopbackWindowsTest.
 */
public final class NsdResolveTransportTest {
    private static int checks;
    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
        checks++;
    }
    private static void await(BooleanSupplier ready, String message) throws InterruptedException {
        long deadline = System.nanoTime() + 10_000_000_000L;
        while (!ready.getAsBoolean()) {
            if (System.nanoTime() > deadline) throw new AssertionError("Timeout: " + message);
            Thread.sleep(5);
        }
        checks++;
    }

    // --- independent wire encoder ----------------------------------------------------
    static byte[] name(String... labels) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        for (String label : labels) {
            byte[] b = label.getBytes(StandardCharsets.UTF_8);
            out.write(b.length);
            out.write(b, 0, b.length);
        }
        out.write(0);
        return out.toByteArray();
    }
    static byte[] rr(byte[] owner, int type, boolean flush, long ttl, byte[] rdata) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write(owner, 0, owner.length);
        out.write(type >> 8); out.write(type);
        out.write(flush ? 0x80 : 0); out.write(1);
        out.write((int) (ttl >> 24)); out.write((int) (ttl >> 16)); out.write((int) (ttl >> 8)); out.write((int) ttl);
        out.write(rdata.length >> 8); out.write(rdata.length);
        out.write(rdata, 0, rdata.length);
        return out.toByteArray();
    }
    static byte[] response(byte[]... records) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] header = {0, 0, (byte) 0x84, 0, 0, 0, 0, (byte) records.length, 0, 0, 0, 0};
        out.write(header, 0, header.length);
        for (byte[] r : records) out.write(r, 0, r.length);
        return out.toByteArray();
    }
    static byte[] srv(int port, byte[] target) {
        byte[] out = new byte[6 + target.length];
        out[4] = (byte) (port >> 8); out[5] = (byte) port;
        System.arraycopy(target, 0, out, 6, target.length);
        return out;
    }
    static byte[] txt(byte[]... strings) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        for (byte[] s : strings) { out.write(s.length); out.write(s, 0, s.length); }
        return out.toByteArray();
    }
    static byte[] bytes(String s) { return s.getBytes(StandardCharsets.UTF_8); }
    static byte[] concat(byte[] a, byte[] b) {
        byte[] out = Arrays.copyOf(a, a.length + b.length);
        System.arraycopy(b, 0, out, a.length, b.length);
        return out;
    }

    static final String INSTANCE = "Owned.שלום\\x";
    static final byte[] OWNER = name(INSTANCE, "_gesher", "_tcp", "local");
    static final byte[] HOST = name("host", "local");
    static final byte[] BINARY = concat(bytes("bin="), new byte[] {'a', 0, (byte) 0xff, '=', 'z'});
    static final byte[] V4 = {(byte) 192, (byte) 168, 7, 9};
    static final byte[] V6 = {(byte) 0xfe, (byte) 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

    static byte[] complete(long ttl, byte[] txtData) {
        return response(rr(OWNER, 33, true, ttl, srv(4242, HOST)), rr(OWNER, 16, true, ttl, txtData),
                rr(HOST, 1, true, ttl, V4), rr(HOST, 28, true, ttl, V6));
    }

    // --- transport fixture -------------------------------------------------------------
    static final class Transport implements WindowsNsdResolver.Transport {
        final Map<Long, ArrayDeque<byte[]>> inbound = Collections.synchronizedMap(new HashMap<>());
        final List<String> events = Collections.synchronizedList(new ArrayList<>());
        final List<byte[]> sent = Collections.synchronizedList(new ArrayList<>());
        volatile int[] interfaces = {7};
        volatile boolean refuse;
        final AtomicLong next = new AtomicLong(1);
        public int[] interfaces() { return interfaces; }
        public long open(int index, int family) {
            if (refuse) return -10048;
            long id = next.getAndIncrement();
            inbound.put(id, new ArrayDeque<>());
            events.add("open " + index + " " + family + " " + id);
            return id;
        }
        /** When set, every query is answered on the socket that sent it (a QU responder). */
        volatile byte[] answer;
        final AtomicLong polls = new AtomicLong();
        /** Replies to drop (one per socket a question goes out on), as a lossy network. */
        volatile int drop;
        public int send(long handle, byte[] packet) {
            sent.add(packet);
            byte[] reply = answer;
            if (reply != null && drop > 0) {
                drop--;
                return 0;
            }
            if (reply != null) deliver(handle, reply);
            return 0;
        }
        public int poll(long[] handles, int timeout) {
            polls.incrementAndGet();
            long deadline = System.nanoTime() + timeout * 1_000_000L;
            do {
                synchronized (inbound) {
                    for (int i = 0; i < handles.length; i++) {
                        ArrayDeque<byte[]> q = inbound.get(handles[i]);
                        if (q != null && !q.isEmpty()) return i;
                    }
                }
                try { Thread.sleep(1); } catch (InterruptedException e) { return -1; }
            } while (System.nanoTime() < deadline);
            return -1;
        }
        /** A new interface list is an address change. */
        public long addressGeneration() { return System.identityHashCode(interfaces); }
        public byte[] receive(long handle, int timeout) {
            ArrayDeque<byte[]> q = inbound.get(handle);
            synchronized (inbound) { if (q != null && !q.isEmpty()) return q.poll(); }
            return null;
        }
        public void close(long handle) { events.add("close " + handle); inbound.remove(handle); }
        void deliver(long handle, byte[] packet) {
            synchronized (inbound) {
                ArrayDeque<byte[]> q = inbound.get(handle);
                if (q != null) q.add(packet);
            }
        }
        int open() { return inbound.size(); }
    }

    static final class Events implements WindowsNsdResolver.Callback {
        final List<String> log = Collections.synchronizedList(new ArrayList<>());
        volatile WindowsNsdResolver.Result last;
        public void updated(WindowsNsdResolver.Result r) { last = r; log.add("updated"); }
        public void lost() { log.add("lost"); }
        public void failed(int error) { log.add("failed " + error); }
        public void stopped() { log.add("stopped"); }
        int count(String event) { synchronized (log) { return Collections.frequency(log, event); } }
    }

    static WindowsNsdResolver.Worker worker(Transport transport, boolean once, Events events,
            WindowsNsd.Scope scope) {
        WindowsNsdResolver.Worker worker = new WindowsNsdResolver.Worker(transport, INSTANCE, "_gesher._tcp.",
                scope, once, events, () -> System.nanoTime() / 1_000_000L, () -> 1_000_000L);
        worker.start();
        return worker;
    }

    public static void main(String[] args) throws Exception {
        codec();
        resolveOnce();
        subscription();
        failures();
        registration();
        System.out.println("NsdResolveTransportTest all passed: " + checks);
    }

    static void codec() {
        List<MdnsMessage.Record> records = MdnsMessage.parseResponse(complete(120, txt(BINARY, bytes("flag"))));
        check(records.size() == 4, "Four records decoded");
        check(MdnsMessage.text(records.get(0).name[0]).equals(INSTANCE), "Instance label keeps dot, backslash and Unicode");
        check(records.get(0).port == 4242 && records.get(0).cacheFlush, "SRV port and cache-flush bit");
        List<byte[]> strings = MdnsMessage.txtStrings(records.get(1).rdata);
        check(strings.size() == 2 && Arrays.equals(strings.get(0), BINARY), "TXT bytes exact, including NUL and 0xff");
        check(MdnsMessage.txtStrings(new byte[] {0}).isEmpty(), "Empty TXT string skipped");
        // Compression pointer back to the SRV owner.
        byte[] compressed = response(rr(OWNER, 33, false, 10, srv(1, HOST)),
                rr(new byte[] {(byte) 0xc0, 12}, 16, false, 10, txt(bytes("a=b"))));
        check(MdnsMessage.sameName(MdnsMessage.parseResponse(compressed).get(1).name,
                MdnsMessage.parseResponse(compressed).get(0).name), "Compressed owner resolves");
        byte[] loop = response(rr(new byte[] {(byte) 0xc0, 12}, 16, false, 10, new byte[] {0}));
        boolean rejected = false;
        try { MdnsMessage.parseResponse(loop); } catch (IllegalArgumentException expected) { rejected = true; }
        check(rejected, "Pointer loop rejected");
        byte[] truncated = Arrays.copyOf(complete(120, txt(BINARY)), 40);
        rejected = false;
        try { MdnsMessage.parseResponse(truncated); } catch (IllegalArgumentException expected) { rejected = true; }
        check(rejected, "Truncated message rejected");
        byte[] query = complete(120, txt(BINARY));
        query[2] = 0;
        check(MdnsMessage.parseResponse(query) == null, "Query is not a response");
        byte[] error = complete(120, txt(BINARY));
        error[3] = 3;
        check(MdnsMessage.parseResponse(error) == null, "Error response ignored");
        byte[] packet = MdnsMessage.query(List.of(new MdnsMessage.Question(
                MdnsMessage.labels(INSTANCE, "_gesher", "_tcp", "local"), 33)));
        check(Arrays.equals(Arrays.copyOfRange(packet, 12, 12 + OWNER.length), OWNER), "Query name is one instance label");
        check((packet[12 + OWNER.length + 2] & 0x80) == 0, "Multicast (QM) question");
        byte[] qu = MdnsMessage.query(List.of(new MdnsMessage.Question(
                MdnsMessage.labels(INSTANCE, "_gesher", "_tcp", "local"), 33)), true);
        check((qu[12 + OWNER.length + 2] & 0x80) != 0 && qu[12 + OWNER.length + 3] == 1,
                "Unicast-response (QU) question, class IN");
        check(MdnsMessage.sameName(MdnsMessage.labels("HOST", "Local"), MdnsMessage.labels("host", "local")),
                "ASCII case folding");
        check(!MdnsMessage.sameName(MdnsMessage.labels("É"), MdnsMessage.labels("é")),
                "Non-ASCII bytes compare exactly");
        check(WindowsNsd.baseType("_gesher._tcp.").equals("_gesher._tcp"), "Trailing dot type");
        check(WindowsNsd.baseType("_printer._gesher._tcp").equals("_gesher._tcp"), "Legacy subtype type");
        check(WindowsNsd.baseType("._gesher._tcp") == null && WindowsNsd.baseType("bad") == null, "Invalid type");
    }

    static boolean asks(Transport transport, byte[] owner, int type) {
        synchronized (transport.sent) {
            for (byte[] packet : transport.sent) {
                for (int i = 12; i + owner.length + 2 <= packet.length; i++) {
                    if (Arrays.equals(Arrays.copyOfRange(packet, i, i + owner.length), owner)
                            && (packet[i + owner.length] & 0xff) == (type >> 8)
                            && (packet[i + owner.length + 1] & 0xff) == (type & 0xff)) return true;
                }
            }
        }
        return false;
    }

    static void resolveOnce() throws Exception {
        Transport transport = new Transport();
        Events events = new Events();
        worker(transport, true, events, () -> new int[] {7});
        await(() -> transport.open() == 2, "IPv4 and IPv6 sockets on the selected interface");
        await(() -> asks(transport, OWNER, 33) && asks(transport, OWNER, 16), "SRV and TXT questions");
        check(!asks(transport, HOST, 1), "No address question before the SRV target is known");
        // SRV and TXT without an address is incomplete.
        transport.deliver(1, response(rr(OWNER, 33, true, 120, srv(4242, HOST)), rr(OWNER, 16, true, 120, txt(BINARY))));
        await(() -> asks(transport, HOST, 1) && asks(transport, HOST, 28), "A/AAAA questions for the SRV target");
        check(events.log.isEmpty(), "No result without an address");
        // Another host's address does not complete it.
        transport.deliver(1, response(rr(name("other", "local"), 1, true, 120, V4)));
        Thread.sleep(100);
        check(events.log.isEmpty(), "Unrelated host address ignored");
        transport.deliver(2, response(rr(HOST, 1, true, 120, V4), rr(HOST, 28, true, 120, V6)));
        await(() -> events.count("updated") == 1, "Complete result");
        WindowsNsdResolver.Result r = events.last;
        check(r.name.equals(INSTANCE) && r.hostname.equals("host") && r.port == 4242, "Name, hostname and port");
        check(Arrays.equals(r.txt, txt(BINARY)), "TXT RDATA byte-exact");
        check(r.addresses.size() == 2 && r.addresses.get(0).equals(InetAddress.getByAddress(V4)), "IPv4 first");
        check(((Inet6Address) r.addresses.get(1)).getScopeId() == 7, "Link-local IPv6 scoped to the interface");
        check(r.ifIndex == 7 && r.expirationMillis == 1_000_000L + 120_000L, "Interface and SRV expiration");
        await(() -> transport.open() == 0, "One-shot result closes its sockets");
        Thread.sleep(50);
        check(events.log.equals(List.of("updated")), "One-shot result is the only terminal callback");
        transport.deliver(1, complete(120, txt(bytes("late=1"))));
        check(events.count("updated") == 1, "No late callback after the result");
    }

    static void subscription() throws Exception {
        Transport transport = new Transport();
        Events events = new Events();
        WindowsNsdResolver.Worker worker = worker(transport, false, events, () -> transport.interfaces);
        await(() -> transport.open() == 2, "subscription sockets");
        transport.deliver(1, complete(120, txt(BINARY)));
        await(() -> events.count("updated") == 1, "First update");
        transport.deliver(1, complete(120, txt(BINARY)));
        Thread.sleep(100);
        check(events.count("updated") == 1, "Unchanged refresh is not a new update");
        transport.deliver(1, complete(120, txt(bytes("v=2"))));
        await(() -> events.count("updated") == 2, "TXT change updates");
        check(Arrays.equals(events.last.txt, txt(bytes("v=2"))), "Updated TXT");
        // Cache-flush replaces the earlier address set.
        byte[] v4b = {10, 0, 0, 5};
        transport.deliver(1, response(rr(HOST, 1, true, 120, v4b)));
        await(() -> events.count("updated") == 3, "Address change updates");
        check(events.last.addresses.contains(InetAddress.getByAddress(v4b))
                && !events.last.addresses.contains(InetAddress.getByAddress(V4)), "Cache-flush replaced old A");
        // Goodbye (TTL 0) of the SRV loses the service.
        transport.deliver(1, response(rr(OWNER, 33, false, 0, srv(4242, HOST))));
        await(() -> events.count("lost") == 1, "SRV goodbye loses the service");
        transport.deliver(1, complete(120, txt(BINARY)));
        await(() -> events.count("updated") == 4, "Return after loss updates again");
        // Network loss: the interface leaves the scope.
        transport.interfaces = new int[0];
        await(() -> events.count("lost") == 2, "Interface loss loses the service");
        await(() -> transport.open() == 0, "Lost interface sockets closed");
        transport.interfaces = new int[] {7};
        await(() -> transport.open() == 2, "Interface return reopens");
        worker.stop();
        await(() -> events.count("stopped") == 1, "Stop completes");
        await(() -> transport.open() == 0, "Stop closes every socket");
        int size = events.log.size();
        transport.deliver(3, complete(120, txt(BINARY)));
        Thread.sleep(100);
        check(events.log.size() == size && events.log.get(size - 1).equals("stopped"), "Nothing after stopped");
        // Silent expiry: a short TTL ends without a goodbye.
        Transport t2 = new Transport();
        Events e2 = new Events();
        WindowsNsdResolver.Worker w2 = worker(t2, false, e2, () -> new int[] {7});
        await(() -> t2.open() == 2, "expiry sockets");
        t2.deliver(1, complete(1, txt(BINARY)));
        await(() -> e2.count("updated") == 1, "Short-lived update");
        await(() -> e2.count("lost") == 1, "TTL expiry loses the service");
        w2.stop();
        await(() -> e2.count("stopped") == 1, "expiry stop");
    }

    static void failures() throws Exception {
        Transport refused = new Transport();
        refused.refuse = true;
        Events events = new Events();
        worker(refused, true, events, () -> new int[] {7});
        await(() -> events.count("failed 0") == 1, "Unopenable interface fails the request");
        Thread.sleep(50);
        check(events.log.size() == 1, "Failure is the only terminal callback");
        Events bad = new Events();
        new WindowsNsdResolver.Worker(new Transport(), INSTANCE, "not a type", () -> new int[] {7}, true, bad,
                System::currentTimeMillis, System::currentTimeMillis).start();
        await(() -> bad.count("failed 0") == 1, "Invalid type fails");
        Transport empty = new Transport();
        Events waiting = new Events();
        WindowsNsdResolver.Worker idle = worker(empty, true, waiting, () -> new int[0]);
        Thread.sleep(100);
        check(waiting.log.isEmpty() && empty.open() == 0, "No interface waits without failing or fallback");
        idle.stop();
        await(() -> waiting.count("stopped") == 1, "Waiting request stops");
        // Malformed packets never change state.
        Transport noisy = new Transport();
        Events quiet = new Events();
        WindowsNsdResolver.Worker w = worker(noisy, false, quiet, () -> new int[] {7});
        await(() -> noisy.open() == 2, "noisy sockets");
        noisy.deliver(1, new byte[] {1, 2, 3});
        noisy.deliver(1, Arrays.copyOf(complete(120, txt(BINARY)), 50));
        byte[] asQuery = complete(120, txt(BINARY));
        asQuery[2] = 0;
        noisy.deliver(1, asQuery);
        Thread.sleep(100);
        check(quiet.log.isEmpty(), "Malformed and query packets ignored");
        w.stop();
        await(() -> quiet.count("stopped") == 1, "noisy stop");
        // A one-shot resolution nobody answers ends with a failure, never a hang.
        Transport silent = new Transport();
        Events timed = new Events();
        new WindowsNsdResolver.Worker(silent, INSTANCE, "_gesher._tcp", () -> new int[] {7}, true, timed,
                () -> System.nanoTime() / 1_000_000L, System::currentTimeMillis, 300).start();
        await(() -> timed.count("failed 0") == 1, "Unanswered resolution times out");
        await(() -> silent.open() == 0, "Timed-out resolution closes its sockets");
        check(WindowsNsdResolver.RESOLVE_TIMEOUT_MILLIS == 30_000, "Production resolve bound");
        // Every question asks for a unicast answer; goodbyes are not heard, so silence
        // to two SRV questions loses a subscribed service (RFC 6762 section 10.5).
        Transport responder = new Transport();
        responder.answer = complete(120, txt(BINARY));
        Events poof = new Events();
        WindowsNsdResolver.Worker p = worker(responder, false, poof, () -> new int[] {7});
        await(() -> poof.count("updated") == 1, "Answered subscription");
        boolean allQu = true;
        synchronized (responder.sent) {
            for (byte[] q : responder.sent) {
                int at = 12 + OWNER.length;
                if (q.length > at + 2 && Arrays.equals(Arrays.copyOfRange(q, 12, at), OWNER)) {
                    allQu &= (q[at + 2] & 0x80) != 0;
                }
            }
        }
        check(allQu, "Questions carry the QU bit");
        long before = responder.polls.get();
        Thread.sleep(1000);
        check(responder.polls.get() - before <= 6, "An idle subscription waits instead of spinning: "
                + (responder.polls.get() - before) + " waits in 1 s");
        responder.answer = null;
        long silenceAt = System.nanoTime();
        long deadline = System.nanoTime() + 20_000_000_000L;
        while (poof.count("lost") == 0 && System.nanoTime() < deadline) Thread.sleep(20);
        check(poof.count("lost") == 1, "Unanswered refresh questions lose the service");
        long seconds = (System.nanoTime() - silenceAt) / 1_000_000_000L;
        check(seconds <= WindowsNsdResolver.REFRESH_MILLIS / 1000 + 3, "Loss within a refresh period: " + seconds + " s");
        responder.answer = complete(120, txt(BINARY));
        await(() -> poof.count("updated") == 2, "Answered again after loss");
        p.stop();
        await(() -> poof.count("stopped") == 1, "poof stop");
        // Answers to an ephemeral port often carry TTL 10 s (RFC 6762 section 6.7). The
        // refresh goes out at 80% of it, and one lost reply is confirmed by the next
        // question before the record could be treated as expired: no false loss.
        Transport lossy = new Transport();
        lossy.answer = complete(10, txt(BINARY));
        Events steady = new Events();
        WindowsNsdResolver.Worker l = worker(lossy, false, steady, () -> new int[] {7});
        await(() -> steady.count("updated") == 1, "10 s TTL subscription");
        lossy.drop = 2;  // the next question's replies on both sockets are lost
        long until = System.nanoTime() + 22_000_000_000L;
        while (System.nanoTime() < until && steady.count("lost") == 0) Thread.sleep(50);
        check(lossy.drop == 0, "A refresh question went out (and its reply was dropped)");
        check(steady.count("lost") == 0 && steady.count("updated") == 1,
                "One lost reply with a 10 s TTL is not a loss: " + steady.log);
        l.stop();
        await(() -> steady.count("stopped") == 1, "lossy stop");
        // A peer that appears after the back-off has grown (questions 16 s apart) with
        // TTL 10: its answer resets the schedule, so the refresh goes out before the
        // records expire and the service is not lost and found again.
        Transport late = new Transport();
        Events lateEvents = new Events();
        WindowsNsdResolver.Worker lw = worker(late, false, lateEvents, () -> new int[] {7});
        await(() -> late.open() == 2, "late sockets");
        Thread.sleep(20_000);
        late.answer = complete(10, txt(BINARY));
        late.deliver(1, complete(10, txt(BINARY)));
        await(() -> lateEvents.count("updated") == 1, "Late peer found");
        Thread.sleep(15_000);
        check(lateEvents.count("lost") == 0 && lateEvents.count("updated") == 1,
                "A late peer with TTL 10 stays found: " + lateEvents.log);
        lw.stop();
        await(() -> lateEvents.count("stopped") == 1, "late stop");
        // A TTL-10 peer is refreshed once per 80% of its lifetime (8 s), not twice: each
        // answer schedules one question, after all its records are in.
        Transport rate = new Transport();
        rate.answer = complete(10, txt(BINARY));
        Events rateEvents = new Events();
        WindowsNsdResolver.Worker rw = worker(rate, false, rateEvents, () -> new int[] {7});
        await(() -> rateEvents.count("updated") == 1, "rate subscription");
        Thread.sleep(1500);
        int sentBefore = rate.sent.size();
        Thread.sleep(17_000);
        int questions = (rate.sent.size() - sentBefore) / 2;  // each question goes out on both sockets
        check(questions >= 2 && questions <= 3, "Refresh questions in 17 s for TTL 10: " + questions);
        check(rateEvents.count("lost") == 0, "No loss while refreshing a TTL-10 peer");
        rw.stop();
        await(() -> rateEvents.count("stopped") == 1, "rate stop");
        // An SRV without addresses after a long silence: A/AAAA are asked for about a
        // second later, not after the back-off interval.
        Transport bare = new Transport();
        Events bareEvents = new Events();
        WindowsNsdResolver.Worker bw = worker(bare, true, bareEvents, () -> new int[] {7});
        await(() -> bare.open() == 2, "bare sockets");
        Thread.sleep(20_000);
        bare.deliver(1, response(rr(OWNER, 33, true, 10, srv(4242, HOST)), rr(OWNER, 16, true, 10, txt(BINARY))));
        long asked = System.nanoTime() + 3_000_000_000L;
        while (System.nanoTime() < asked && !asks(bare, HOST, 1)) Thread.sleep(20);
        check(asks(bare, HOST, 1) && asks(bare, HOST, 28), "Addresses asked for within a few seconds of the SRV");
        bw.stop();
        await(() -> bareEvents.count("stopped") == 1, "bare stop");
    }

    // --- registration worker ---------------------------------------------------------
    static final class Driver implements WindowsNsdRegistration.Driver {
        final ArrayDeque<String[]> events = new ArrayDeque<>();
        final List<String> calls = Collections.synchronizedList(new ArrayList<>());
        volatile long registerResult = 5;
        volatile int deregisterResult = 9506;  // DNS_REQUEST_PENDING: a completion follows
        volatile String[] lastProperties;
        public synchronized long register(String instance, String host, int port, String[] keys, String[] values,
                int index) {
            calls.add("register " + instance + " " + host + " " + port + " " + index);
            lastProperties = concatStrings(keys, values);
            return registerResult;
        }
        public String[] poll(long id, int timeout) {
            synchronized (this) { if (!events.isEmpty()) return events.poll(); }
            try { Thread.sleep(5); } catch (InterruptedException ignored) { }
            return null;
        }
        public int cancel(long id) { calls.add("cancel"); return 0; }
        public int deregister(long id) { calls.add("deregister"); return deregisterResult; }
        public boolean release(long id) { calls.add("release"); return true; }
        public String hostName() { return "PCNAME"; }
        synchronized void complete(String kind, int status, String name) {
            events.add(new String[] {kind, Integer.toString(status), name});
        }
    }
    static String[] concatStrings(String[] a, String[] b) {
        String[] out = Arrays.copyOf(a, a.length + b.length);
        System.arraycopy(b, 0, out, a.length, b.length);
        return out;
    }
    static final class RegEvents implements WindowsNsdRegistration.Callback {
        final List<String> log = Collections.synchronizedList(new ArrayList<>());
        public void registered(String name) { log.add("registered " + name); }
        public void failed(int error) { log.add("failed " + error); }
        public void unregistered() { log.add("unregistered"); }
        public void unregisterFailed(int error) { log.add("unregisterFailed " + error); }
    }
    static WindowsNsdRegistration.Worker register(Driver driver, RegEvents events) {
        WindowsNsdRegistration.Worker worker = new WindowsNsdRegistration.Worker(driver,
                new WindowsNsdRegistration.Request("Printer", "_gesher._tcp", 631, new String[] {"k"},
                        new String[] {"v"}, 0), events);
        worker.start();
        return worker;
    }

    static void registration() throws Exception {
        Driver driver = new Driver();
        RegEvents events = new RegEvents();
        WindowsNsdRegistration.Worker worker = register(driver, events);
        await(() -> !driver.calls.isEmpty(), "register call");
        check(driver.calls.get(0).equals("register Printer._gesher._tcp.local PCNAME.local 631 0"),
                "Windows instance, host and port " + driver.calls.get(0));
        driver.complete("r", 0, "Printer(1)._gesher._tcp.local");
        await(() -> events.log.contains("registered Printer(1)"), "Windows-selected name reported");
        worker.unregister();
        await(() -> driver.calls.contains("deregister"), "Unregister deregisters");
        check(events.log.size() == 1, "No terminal before the deregistration completes");
        driver.complete("d", 0, "");
        await(() -> events.log.contains("unregistered"), "Deregistration completion");
        check(driver.calls.contains("release") && events.log.size() == 2, "Released; exactly one terminal");

        Driver early = new Driver();
        RegEvents earlyEvents = new RegEvents();
        WindowsNsdRegistration.Worker earlyWorker = register(early, earlyEvents);
        await(() -> !early.calls.isEmpty(), "early register");
        earlyWorker.unregister();
        await(() -> early.calls.contains("cancel"), "Pending registration cancelled");
        early.complete("r", 1223, "");
        await(() -> earlyEvents.log.equals(List.of("unregistered")), "Cancelled registration is unregistered only");
        check(!early.calls.contains("deregister"), "Nothing to deregister after cancellation");

        Driver race = new Driver();
        RegEvents raceEvents = new RegEvents();
        WindowsNsdRegistration.Worker raceWorker = register(race, raceEvents);
        await(() -> !race.calls.isEmpty(), "race register");
        raceWorker.unregister();
        await(() -> race.calls.contains("cancel"), "race cancel");
        race.complete("r", 0, "Printer._gesher._tcp.local");
        await(() -> race.calls.contains("deregister"), "Completed-before-cancel registration is deregistered");
        race.complete("d", 0, "");
        await(() -> raceEvents.log.equals(List.of("unregistered")), "No registered callback after unregister");

        Driver refused = new Driver();
        refused.registerResult = -87;
        RegEvents refusedEvents = new RegEvents();
        register(refused, refusedEvents);
        await(() -> refusedEvents.log.equals(List.of("failed 0")), "Rejected DnsServiceRegister fails");

        Driver conflict = new Driver();
        RegEvents conflictEvents = new RegEvents();
        register(conflict, conflictEvents);
        await(() -> !conflict.calls.isEmpty(), "failing register");
        conflict.complete("r", 9002, "");
        await(() -> conflictEvents.log.equals(List.of("failed 0")), "Failed completion fails");
        check(conflict.calls.contains("release"), "Failed registration released");

        Driver stuck = new Driver();
        RegEvents stuckEvents = new RegEvents();
        WindowsNsdRegistration.Worker stuckWorker = register(stuck, stuckEvents);
        await(() -> !stuck.calls.isEmpty(), "stuck register");
        stuck.complete("r", 0, "Printer._gesher._tcp.local");
        await(() -> stuckEvents.log.size() == 1, "stuck registered");
        stuckWorker.unregister();
        await(() -> stuck.calls.contains("deregister"), "stuck deregister");
        stuck.complete("d", 9701, "");
        await(() -> stuckEvents.log.contains("unregisterFailed 0"), "Failed deregistration reported once");
        check(stuck.calls.contains("release"), "Storage released once Windows completed the failed request");

        // DnsServiceDeRegister completing synchronously (ERROR_SUCCESS) is the completion.
        Driver sync = new Driver();
        sync.deregisterResult = 0;
        RegEvents syncEvents = new RegEvents();
        WindowsNsdRegistration.Worker syncWorker = register(sync, syncEvents);
        await(() -> !sync.calls.isEmpty(), "sync register");
        sync.complete("r", 0, "Printer._gesher._tcp.local");
        await(() -> syncEvents.log.size() == 1, "sync registered");
        syncWorker.unregister();
        await(() -> syncEvents.log.contains("unregistered"), "Synchronous deregistration completes at once");
        check(sync.calls.contains("release"), "Synchronously deregistered storage released");

        // A deregistration Windows never completes ends, bounded, in unregisterFailed.
        Driver lost = new Driver();
        RegEvents lostEvents = new RegEvents();
        WindowsNsdRegistration.Worker lostWorker = register(lost, lostEvents);
        await(() -> !lost.calls.isEmpty(), "lost register");
        lost.complete("r", 0, "Printer._gesher._tcp.local");
        await(() -> lostEvents.log.size() == 1, "lost registered");
        long unregisteredAt = System.nanoTime();
        lostWorker.unregister();
        long limit = System.nanoTime() + 20_000_000_000L;
        while (!lostEvents.log.contains("unregisterFailed 0") && System.nanoTime() < limit) Thread.sleep(20);
        check(lostEvents.log.contains("unregisterFailed 0"), "Missing deregistration completion is reported");
        check(System.nanoTime() - unregisteredAt < 15_000_000_000L, "within the deregistration bound");

        Map<String, byte[]> attributes = new LinkedHashMap<>();
        attributes.put("flag", null);
        attributes.put("name", bytes("שלום"));
        String[][] properties = WindowsNsdRegistration.properties(attributes);
        check(properties != null && properties[1][0] == null && properties[1][1].equals("שלום"),
                "Boolean and UTF-8 attributes are representable");
        attributes.put("empty", new byte[0]);
        check(WindowsNsdRegistration.properties(attributes) == null, "Empty value (key=) is not representable");
        attributes.remove("empty");
        attributes.put("bin", new byte[] {'a', 0});
        check(WindowsNsdRegistration.properties(attributes) == null, "NUL is not representable");
        attributes.put("bin", new byte[] {(byte) 0xff});
        check(WindowsNsdRegistration.properties(attributes) == null, "Invalid UTF-8 is not representable");
        String long64 = "a".repeat(62) + "שלום";
        check(WindowsNsdRegistration.truncateName(long64).equals("a".repeat(62)),
                "Instance names are cut to 63 UTF-8 bytes at a code point");
    }
}
