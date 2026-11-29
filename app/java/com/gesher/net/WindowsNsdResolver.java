/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.net;

import java.io.IOException;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.net.UnknownHostException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.function.LongSupplier;

/**
 * DNS-SD instance resolution over real mDNS traffic on Windows interfaces.
 *
 * <p>Windows' DNS-SD resolve API returns TXT data as UTF-16 strings, which cannot carry
 * Android's arbitrary TXT bytes (NUL, invalid UTF-8). This resolver therefore sends
 * multicast questions (SRV, TXT, then A/AAAA of the SRV target) with the QU bit from
 * a per-interface socket on an ephemeral port, receives the responders' unicast
 * answers and decodes them itself, keeping TXT RDATA byte-exact. It never listens
 * on UDP 5353: no inbound firewall rule is involved (Windows admits a unicast
 * response to a multicast query) and Windows' own responder keeps port 5353. A
 * result is reported only from an unexpired SRV, an observed TXT record and at
 * least one address of the SRV target on the same interface.
 *
 * <p>Unsolicited announcements and goodbyes are multicast to port 5353, so a
 * subscription re-queries at most every {@value #REFRESH_MILLIS} ms and treats two
 * consecutive unanswered SRV questions as the service's loss (RFC 6762 section
 * 10.5). One-shot resolution ends with a failure after {@value #RESOLVE_TIMEOUT_MILLIS} ms
 * without a complete answer.
 *
 * <p>One worker thread owns the sockets and the record cache of a request. One-shot
 * resolution ends with its first complete result; a subscription reports every
 * change and loss until it is stopped. Exactly one terminal callback is delivered:
 * the one-shot result, {@link Callback#failed} or {@link Callback#stopped}.
 */
public final class WindowsNsdResolver {
    private WindowsNsdResolver() {}

    /** Native boundary; fixtures pass substitutes explicitly. */
    public interface Transport {
        int[] interfaces() throws IOException;
        /** Returns a handle (&gt; 0) or a negated Windows error. Family is 4 or 6. */
        long open(int ifIndex, int family);
        /** Returns 0 or a Windows error. */
        int send(long handle, byte[] packet);
        /** One received response from source port 5353, or null after the timeout. */
        byte[] receive(long handle, int timeoutMillis);
        void close(long handle);
        /** Waits until one of the sockets is readable: its position, or -1 after the timeout. */
        int poll(long[] handles, int timeoutMillis);
        /** Changes whenever Windows reports an interface or address change. */
        long addressGeneration();
    }

    public static final long RESOLVE_TIMEOUT_MILLIS = 30_000;
    public static final long REFRESH_MILLIS = 10_000;

    public static final class Result {
        public final String name;
        public final String hostname;
        public final int port;
        public final byte[] txt;
        public final List<InetAddress> addresses;
        public final int ifIndex;
        /** Wall-clock milliseconds when the SRV record expires. */
        public final long expirationMillis;

        Result(String name, String hostname, int port, byte[] txt, List<InetAddress> addresses,
                int ifIndex, long expirationMillis) {
            this.name = name; this.hostname = hostname; this.port = port; this.txt = txt;
            this.addresses = addresses; this.ifIndex = ifIndex; this.expirationMillis = expirationMillis;
        }

        boolean sameService(Result other) {
            return other != null && name.equals(other.name) && hostname.equals(other.hostname)
                    && port == other.port && Arrays.equals(txt, other.txt)
                    && addresses.equals(other.addresses) && ifIndex == other.ifIndex;
        }
    }

    public interface Callback {
        void updated(Result result);
        void lost();
        void failed(int androidError);
        void stopped();
    }

    public interface Session { void stop(); }

    public interface Factory {
        Session start(String name, String type, WindowsNsd.Scope scope, boolean once, Callback callback);
    }

    /** Production factory; the native transport loads only when a request starts. */
    public static Factory factory() {
        return (name, type, scope, once, callback) -> {
            Worker worker = new Worker(WindowsNsd.mdnsTransport(), name, type, scope, once, callback,
                    () -> System.nanoTime() / 1_000_000L, System::currentTimeMillis);
            worker.start();
            return worker;
        };
    }

    private static final int MAX_INTERFACES = 64;
    private static final int MAX_ADDRESSES = 64;
    private static final long MAX_QUERY_INTERVAL = 60_000;

    private static final class Srv {
        final byte[][] owner;
        final byte[][] target;
        final int port;
        final long received, expiry, wallExpiry, ttlMillis;
        Srv(byte[][] owner, byte[][] target, int port, long received, long ttlMillis, long wallNow) {
            this.owner = owner; this.target = target; this.port = port; this.received = received;
            this.ttlMillis = ttlMillis; this.expiry = received + ttlMillis; this.wallExpiry = wallNow + ttlMillis;
        }
        long refreshAt() { return received + ttlMillis * 4 / 5; }
    }

    private static final class Timed {
        final byte[] data;
        final byte[][] owner;
        final int type;
        final long received, ttlMillis;
        Timed(byte[] data, byte[][] owner, int type, long received, long ttlMillis) {
            this.data = data; this.owner = owner; this.type = type; this.received = received; this.ttlMillis = ttlMillis;
        }
        long expiry() { return received + ttlMillis; }
        long refresh() { return received + ttlMillis * 4 / 5; }
    }

    private static final class Link {
        final int index;
        final long generation;
        final long[] handles = new long[2];  // IPv4, IPv6
        Srv srv;
        Timed txt;
        final List<Timed> addresses = new ArrayList<>();
        long nextQuery;
        long interval = 1000;
        byte[][] queriedTarget;
        int unanswered;      // SRV questions sent since the last SRV answer
        long lastSrvQuery;
        Link(int index, long generation) { this.index = index; this.generation = generation; }
    }

    /** One request: its sockets, cache and callback are confined to this worker. */
    public static final class Worker implements Session, Runnable {
        private final Transport transport;
        private final byte[][] instance;
        private WindowsNsd.Scope scope;
        private final boolean once;
        private Callback callback;
        private final LongSupplier clock;
        private final LongSupplier wallClock;
        private final Map<Integer, Link> links = new TreeMap<>();
        private volatile boolean stop;
        private Result reported;
        private int reportedIndex = -1;
        private boolean resolved;
        private int failure = -1;
        private boolean firstReconcile = true;

        private final long resolveTimeout;
        private final Object wake = new Object();

        /** Explicit seam for isolated fixtures; production uses {@link #factory()}. */
        public Worker(Transport transport, String name, String type, WindowsNsd.Scope scope, boolean once,
                Callback callback, LongSupplier clock, LongSupplier wallClock) {
            this(transport, name, type, scope, once, callback, clock, wallClock, RESOLVE_TIMEOUT_MILLIS);
        }

        public Worker(Transport transport, String name, String type, WindowsNsd.Scope scope, boolean once,
                Callback callback, LongSupplier clock, LongSupplier wallClock, long resolveTimeout) {
            this.resolveTimeout = resolveTimeout;
            this.transport = transport;
            this.scope = scope;
            this.once = once;
            this.callback = callback;
            this.clock = clock;
            this.wallClock = wallClock;
            String base = WindowsNsd.baseType(type);
            if (base == null || name == null || name.isEmpty()) {
                instance = null;
            } else {
                String[] parts = base.split("\\.");
                instance = MdnsMessage.concat(MdnsMessage.concat(MdnsMessage.labels(name),
                        MdnsMessage.labels(parts)), MdnsMessage.labels("local"));
            }
        }

        public void start() {
            Thread thread = new Thread(this, "Gesher-NsdResolve");
            thread.setDaemon(true);
            thread.start();
        }

        @Override public void stop() {
            stop = true;
            synchronized (wake) { wake.notifyAll(); }
        }

        @Override public void run() {
            try {
                if (instance == null || instance[0].length > 63) {
                    failure = 0;
                } else {
                    final long started = clock.getAsLong();
                    long nextScan = 0;
                    long generation = 0;
                    boolean scanned = false;
                    while (!stop && failure < 0 && !resolved) {
                        long now = clock.getAsLong();
                        // Interfaces are re-read when Windows reports a change (and at most
                        // every 30 s as a safety net), not on a fixed short period.
                        long current = transport.addressGeneration();
                        if (!scanned || current != generation || now >= nextScan) {
                            reconcile();
                            scanned = true;
                            generation = current;
                            nextScan = clock.getAsLong() + 30_000;
                            if (failure >= 0) break;
                        }
                        if (once && now - started >= resolveTimeout) {
                            failure = 0;  // bounded: never an endless wait without a callback
                            break;
                        }
                        query();
                        long deadline = Math.min(nextScan, once ? started + resolveTimeout : Long.MAX_VALUE);
                        for (Link link : links.values()) deadline = Math.min(deadline, link.nextQuery);
                        int wait = (int) Math.max(1, Math.min(500, deadline - clock.getAsLong()));
                        receive(wait);
                        expire();
                        evaluate();
                    }
                }
            } catch (IOException | LinkageError | RuntimeException error) {
                if (failure < 0) failure = 0;
            } finally {
                for (Link link : links.values()) close(link);
                links.clear();
                scope = null;
            }
            Callback last = callback;
            callback = null;
            if (last == null || resolved) return;
            if (failure >= 0) last.failed(failure);
            else last.stopped();
        }

        private void close(Link link) {
            for (int i = 0; i < 2; i++) {
                if (link.handles[i] > 0) transport.close(link.handles[i]);
                link.handles[i] = 0;
            }
        }

        private void reconcile() throws IOException {
            Map<Integer, Long> desired = scope.snapshot();
            if (desired.size() > MAX_INTERFACES) { failure = 4; return; }
            Iterator<Link> it = links.values().iterator();
            while (it.hasNext()) {
                Link link = it.next();
                Long generation = desired.get(link.index);
                if (generation == null || generation != link.generation) {
                    close(link);
                    it.remove();
                }
            }
            int attempted = 0, opened = 0;
            for (Map.Entry<Integer, Long> entry : desired.entrySet()) {
                int index = entry.getKey();
                if (index <= 0 || links.containsKey(index)) continue;
                attempted++;
                Link link = new Link(index, entry.getValue());
                long v4 = transport.open(index, 4);
                long v6;
                try {
                    v6 = transport.open(index, 6);
                } catch (RuntimeException | Error error) {
                    if (v4 > 0) transport.close(v4);  // never leak the IPv4 socket
                    throw error;
                }
                link.handles[0] = Math.max(v4, 0);
                link.handles[1] = Math.max(v6, 0);
                if (v4 > 0 || v6 > 0) {
                    opened++;
                    link.nextQuery = clock.getAsLong();
                    links.put(index, link);
                }
            }
            // A request that cannot open a socket on any selected interface at its start
            // is a real failure (permission, API); later interface churn is retried on
            // the next change instead.
            if (firstReconcile && attempted > 0 && opened == 0) failure = 0;
            firstReconcile = false;
        }

        private void query() {
            long now = clock.getAsLong();
            for (Link link : links.values()) {
                if (now < link.nextQuery) continue;
                List<MdnsMessage.Question> questions = new ArrayList<>(4);
                boolean complete = complete(link, now);
                // A subscription keeps asking for the SRV record: an answer confirms the
                // service, silence (POOF) reveals a goodbye this socket cannot hear.
                if (link.srv == null || link.srv.refreshAt() <= now + 1000 || !once) {
                    questions.add(new MdnsMessage.Question(instance, MdnsMessage.TYPE_SRV));
                    if (link.srv != null) {
                        link.unanswered++;
                        link.lastSrvQuery = now;
                    }
                }
                if (link.txt == null || link.txt.refresh() <= now + 1000) {
                    questions.add(new MdnsMessage.Question(instance, MdnsMessage.TYPE_TXT));
                }
                if (link.srv != null) {
                    boolean v4 = false, v6 = false, stale = false;
                    for (Timed address : link.addresses) {
                        if (!MdnsMessage.sameName(address.owner, link.srv.target)) continue;
                        if (address.type == MdnsMessage.TYPE_A) v4 = true; else v6 = true;
                        if (address.refresh() <= now + 1000) stale = true;
                    }
                    if (!v4 && !v6 || stale) {
                        questions.add(new MdnsMessage.Question(link.srv.target, MdnsMessage.TYPE_A));
                        questions.add(new MdnsMessage.Question(link.srv.target, MdnsMessage.TYPE_AAAA));
                    }
                    if (link.queriedTarget == null || !MdnsMessage.sameName(link.queriedTarget, link.srv.target)) {
                        link.queriedTarget = link.srv.target;
                        link.interval = 1000;
                    }
                }
                if (questions.isEmpty()) questions.add(new MdnsMessage.Question(instance, MdnsMessage.TYPE_SRV));
                byte[] packet = MdnsMessage.query(questions, true);
                for (long handle : link.handles) if (handle > 0) transport.send(handle, packet);
                if (complete && link.unanswered > 0) {
                    link.nextQuery = now + 1000;  // confirm a silence quickly
                } else if (complete) {
                    link.nextQuery = Math.max(now + 1000, Math.min(now + REFRESH_MILLIS, nextRefresh(link)));
                    link.interval = 1000;
                } else {
                    link.nextQuery = now + link.interval;
                    link.interval = Math.min(link.interval * 2, MAX_QUERY_INTERVAL);
                }
            }
        }

        private long nextRefresh(Link link) {
            long next = Math.min(link.srv.refreshAt(), link.txt.refresh());
            for (Timed address : link.addresses) {
                if (MdnsMessage.sameName(address.owner, link.srv.target)) next = Math.min(next, address.refresh());
            }
            return next;
        }

        /**
         * One wait over every socket of this request, until a datagram arrives or the
         * next scheduled query; then drains what arrived. With no socket the worker
         * sleeps until that time or until it is stopped.
         */
        private void receive(int timeout) {
            List<Link> owners = new ArrayList<>();
            List<Long> handles = new ArrayList<>();
            for (Link link : links.values()) {
                for (long h : link.handles) {
                    if (h > 0) { owners.add(link); handles.add(h); }
                }
            }
            if (handles.isEmpty()) {
                synchronized (wake) {
                    if (!stop) {
                        try { wake.wait(timeout); } catch (InterruptedException ignored) { /* stop is explicit */ }
                    }
                }
                return;
            }
            long[] array = new long[handles.size()];
            for (int i = 0; i < array.length; i++) array[i] = handles.get(i);
            if (transport.poll(array, timeout) < 0) return;
            for (int i = 0; i < array.length; i++) {
                byte[] packet = transport.receive(array[i], 0);
                for (int n = 0; packet != null && n < 64; n++) {
                    process(owners.get(i), packet);
                    packet = transport.receive(array[i], 0);
                }
            }
        }

        private void process(Link link, byte[] packet) {
            List<MdnsMessage.Record> records;
            try {
                records = MdnsMessage.parseResponse(packet);
            } catch (IllegalArgumentException malformed) {
                return;  // never let a malformed peer packet establish or remove state
            }
            if (records == null) return;
            long now = clock.getAsLong();
            long wall = wallClock.getAsLong();
            final boolean wasComplete = complete(link, now);
            boolean srvAnswer = false;
            Set<String> flushed = new HashSet<>();
            for (MdnsMessage.Record r : records) {
                long ttlMillis = r.ttl * 1000L;
                if (r.type == MdnsMessage.TYPE_SRV && MdnsMessage.sameName(r.name, instance)) {
                    if (r.ttl == 0) {
                        link.srv = null;
                    } else {
                        link.srv = new Srv(r.name, r.target, r.port, now, ttlMillis, wall);
                        srvAnswer = true;
                        if (link.unanswered > 0) {
                            // Confirmed: the next question is due at the earlier of the
                            // refresh interval and 80% of the records' lifetimes (an answer
                            // to an ephemeral port may carry a TTL of only 10 s).
                            link.unanswered = 0;
                            link.nextQuery = link.lastSrvQuery + REFRESH_MILLIS;
                            if (link.txt != null) link.nextQuery = Math.min(link.nextQuery, nextRefresh(link));
                            link.nextQuery = Math.max(link.nextQuery, now + 1000);
                        }
                    }
                } else if (r.type == MdnsMessage.TYPE_TXT && MdnsMessage.sameName(r.name, instance)) {
                    try {
                        MdnsMessage.txtStrings(r.rdata);
                    } catch (IllegalArgumentException malformed) {
                        continue;  // a TXT whose strings overrun its RDATA is not data
                    }
                    if (r.ttl == 0) link.txt = null;
                    else link.txt = new Timed(r.rdata, r.name, r.type, now, ttlMillis);
                } else if (r.type == MdnsMessage.TYPE_A || r.type == MdnsMessage.TYPE_AAAA) {
                    String key = r.type + "/" + key(r.name);
                    if (r.cacheFlush && flushed.add(key)) {
                        // RFC 6762 10.2: a cache-flush record replaces the earlier RRset.
                        link.addresses.removeIf(a -> a.type == r.type && MdnsMessage.sameName(a.owner, r.name));
                    }
                    link.addresses.removeIf(a -> a.type == r.type && MdnsMessage.sameName(a.owner, r.name)
                            && Arrays.equals(a.data, r.rdata));
                    if (r.ttl > 0 && link.addresses.size() < MAX_ADDRESSES) {
                        link.addresses.add(new Timed(r.rdata, r.name, r.type, now, ttlMillis));
                    }
                }
            }
            // An answer that brings an SRV or completes the link resets the back-off a
            // long silence built up: the next question follows the records' lifetimes
            // (a TTL may be only 10 s), and missing TXT/addresses are asked for again
            // about a second later instead of after the back-off interval.
            if (srvAnswer || (!wasComplete && complete(link, now))) {
                link.interval = 1000;
                long due = complete(link, now) ? Math.max(now + 1000, nextRefresh(link)) : now + 1000;
                link.nextQuery = Math.min(link.nextQuery, due);
            }
        }

        private static String key(byte[][] name) {
            StringBuilder out = new StringBuilder();
            for (byte[] label : name) {
                for (byte b : label) {
                    int c = b & 0xff;
                    out.append((char) (c >= 'A' && c <= 'Z' ? c + 32 : c));
                }
                out.append('\u0000');
            }
            return out.toString();
        }

        private void expire() {
            long now = clock.getAsLong();
            for (Link link : links.values()) {
                // Two SRV questions a second apart without an answer: the service is gone
                // (RFC 6762 section 10.5); its goodbye went to port 5353, not to us.
                if (link.srv != null && link.unanswered >= 2 && now - link.lastSrvQuery >= 1000) {
                    link.srv = null;
                    link.txt = null;
                    link.unanswered = 0;
                }
                // While a confirmation question is outstanding, POOF above decides: a
                // record reaching its TTL then (one lost reply) is not a loss by itself.
                if (link.srv != null && link.unanswered > 0) continue;
                if (link.srv != null && link.srv.expiry <= now) link.srv = null;
                if (link.txt != null && link.txt.expiry() <= now) link.txt = null;
                link.addresses.removeIf(a -> a.expiry() <= now);
            }
        }

        private boolean complete(Link link, long now) {
            if (link.srv == null || link.txt == null) return false;
            for (Timed address : link.addresses) {
                if (MdnsMessage.sameName(address.owner, link.srv.target)) return true;
            }
            return false;
        }

        private Result result(Link link) throws UnknownHostException {
            List<InetAddress> v4 = new ArrayList<>(), v6 = new ArrayList<>();
            for (Timed address : link.addresses) {
                if (!MdnsMessage.sameName(address.owner, link.srv.target)) continue;
                if (address.type == MdnsMessage.TYPE_A) {
                    v4.add(InetAddress.getByAddress(address.data));
                } else {
                    boolean linkLocal = (address.data[0] & 0xff) == 0xfe && (address.data[1] & 0xc0) == 0x80;
                    v6.add(linkLocal ? Inet6Address.getByAddress(null, address.data, link.index)
                            : InetAddress.getByAddress(address.data));
                }
            }
            v4.addAll(v6);
            byte[][] target = link.srv.target;
            int labels = target.length;
            if (labels >= 2 && "local".equals(MdnsMessage.text(target[labels - 1]))) labels--;
            StringBuilder host = new StringBuilder();
            for (int i = 0; i < labels; i++) {
                if (i > 0) host.append('.');
                host.append(MdnsMessage.text(target[i]));
            }
            return new Result(MdnsMessage.text(link.srv.owner[0]), host.toString(), link.srv.port,
                    link.txt.data.clone(), java.util.Collections.unmodifiableList(v4), link.index,
                    link.srv.wallExpiry);
        }

        private void evaluate() throws UnknownHostException {
            long now = clock.getAsLong();
            Link chosen = reportedIndex >= 0 ? links.get(reportedIndex) : null;
            if (chosen == null || !complete(chosen, now)) {
                chosen = null;
                for (Link link : links.values()) {
                    if (complete(link, now)) { chosen = link; break; }
                }
            }
            if (chosen == null) {
                if (reported != null) {
                    reported = null;
                    reportedIndex = -1;
                    callback.lost();
                }
                return;
            }
            Result next = result(chosen);
            if (next.sameService(reported)) return;
            reported = next;
            reportedIndex = chosen.index;
            callback.updated(next);
            if (once) resolved = true;
        }
    }
}
