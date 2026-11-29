/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.content.Context;
import android.net.Network;
import android.net.nsd.AdvertisingRequest;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import com.gesher.net.WindowsNsd;
import com.gesher.net.WindowsNsdRegistration;
import com.gesher.net.WindowsNsdResolver;

import java.io.ByteArrayOutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Set;
import java.util.concurrent.Executor;
import java.util.concurrent.RejectedExecutionException;

/**
 * Production NsdManager resolution, service-info subscription and registration over
 * explicitly supplied backends; ordinary construction always uses the Windows ones.
 */
public final class NsdResolveContractTest {
    private static int checks;
    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
        checks++;
    }
    private static void expect(Class<? extends Throwable> type, Runnable action) {
        try { action.run(); } catch (Throwable error) {
            check(type.isInstance(error), "Wrong exception " + error);
            return;
        }
        throw new AssertionError("Missing " + type.getSimpleName());
    }
    private static final class Queue implements Executor {
        final ArrayDeque<Runnable> tasks = new ArrayDeque<>();
        boolean reject;
        public void execute(Runnable task) {
            if (reject) throw new RejectedExecutionException("fixture");
            tasks.add(task);
        }
        void drain() { while (!tasks.isEmpty()) tasks.remove().run(); }
    }
    private static final class Resolution implements WindowsNsdResolver.Session {
        final String name, type;
        final WindowsNsd.Scope scope;
        final boolean once;
        final WindowsNsdResolver.Callback callback;
        int stops;
        Resolution(String name, String type, WindowsNsd.Scope scope, boolean once, WindowsNsdResolver.Callback callback) {
            this.name = name; this.type = type; this.scope = scope; this.once = once; this.callback = callback;
        }
        public void stop() { stops++; }
    }
    private static final class Registration implements WindowsNsdRegistration.Session {
        final WindowsNsdRegistration.Request request;
        final WindowsNsdRegistration.Callback callback;
        int unregisters;
        Registration(WindowsNsdRegistration.Request request, WindowsNsdRegistration.Callback callback) {
            this.request = request; this.callback = callback;
        }
        public void unregister() { unregisters++; }
    }
    private static final List<Resolution> resolutions = new ArrayList<>();
    private static final List<Registration> registrations = new ArrayList<>();
    private static Resolution lastResolution() { return resolutions.get(resolutions.size() - 1); }
    private static Registration lastRegistration() { return registrations.get(registrations.size() - 1); }

    private static final class Browse implements WindowsNsd.Factory {
        public int[] interfaces() { return new int[] {7, 11}; }
        public WindowsNsd.Session start(String type, String subtype, WindowsNsd.Scope scope, WindowsNsd.Callback callback) {
            callback.started();
            return () -> {};
        }
    }

    private static class Resolve implements NsdManager.ResolveListener {
        final List<String> events = new ArrayList<>();
        NsdServiceInfo value;
        public void onResolveFailed(NsdServiceInfo info, int code) { value = info; events.add("failed " + code); }
        public void onServiceResolved(NsdServiceInfo info) { value = info; events.add("resolved"); }
        public void onResolutionStopped(NsdServiceInfo info) { value = info; events.add("stopped"); }
        public void onStopResolutionFailed(NsdServiceInfo info, int code) { events.add("stopfailed " + code); }
    }
    private static final class Subscription implements NsdManager.ServiceInfoCallback {
        final List<String> events = new ArrayList<>();
        NsdServiceInfo value;
        public void onServiceInfoCallbackRegistrationFailed(int code) { events.add("failed " + code); }
        public void onServiceUpdated(NsdServiceInfo info) { value = info; events.add("updated"); }
        public void onServiceLost() { events.add("lost"); }
        public void onServiceInfoCallbackUnregistered() { events.add("unregistered"); }
    }
    private static final class Register implements NsdManager.RegistrationListener {
        final List<String> events = new ArrayList<>();
        NsdServiceInfo value;
        public void onRegistrationFailed(NsdServiceInfo info, int code) { value = info; events.add("failed " + code); }
        public void onUnregistrationFailed(NsdServiceInfo info, int code) { value = info; events.add("unregfailed " + code); }
        public void onServiceRegistered(NsdServiceInfo info) { value = info; events.add("registered"); }
        public void onServiceUnregistered(NsdServiceInfo info) { value = info; events.add("unregistered"); }
    }

    static byte[] txt(byte[]... strings) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        for (byte[] s : strings) { out.write(s.length); out.write(s, 0, s.length); }
        return out.toByteArray();
    }
    static byte[] b(String s) { return s.getBytes(StandardCharsets.UTF_8); }

    private static WindowsNsdResolver.Result result(byte[] txt) throws Exception {
        Constructor<WindowsNsdResolver.Result> c = WindowsNsdResolver.Result.class.getDeclaredConstructor(
                String.class, String.class, int.class, byte[].class, List.class, int.class, long.class);
        c.setAccessible(true);
        return c.newInstance("Owned.שלום", "host", 4242, txt,
                List.of(InetAddress.getByName("192.168.7.9"), InetAddress.getByName("fd00::9")), 7,
                1_700_000_123_456L);
    }

    private static NsdServiceInfo info(String name, String type, int port) {
        NsdServiceInfo info = new NsdServiceInfo();
        info.setServiceName(name);
        info.setServiceType(type);
        info.setPort(port);
        return info;
    }

    public static void main(String[] args) throws Exception {
        // android.util.Log's natives (NsdServiceInfo logs large TXT): the host JVM
        // gets a host library, ART the real libandroid_runtime.
        if (args.length > 0) System.load(args[0]);
        else System.loadLibrary("android_runtime");
        Queue service = new Queue();
        Queue app = new Queue();
        Constructor<NsdManager> c = NsdManager.class.getDeclaredConstructor(Context.class, Executor.class,
                WindowsNsd.Factory.class, WindowsNsdResolver.Factory.class, WindowsNsdRegistration.Factory.class);
        c.setAccessible(true);
        NsdManager manager = c.newInstance(null, service, new Browse(),
                (WindowsNsdResolver.Factory) (name, type, scope, once, callback) -> {
                    Resolution r = new Resolution(name, type, scope, once, callback);
                    resolutions.add(r);
                    return r;
                },
                (WindowsNsdRegistration.Factory) (request, callback) -> {
                    Registration r = new Registration(request, callback);
                    registrations.add(r);
                    return r;
                });

        // --- resolution ---
        Resolve resolve = new Resolve();
        NsdServiceInfo target = info("Owned.שלום", "_gesher._tcp.", 0);
        target.setNetwork(new Network(107));
        manager.resolveService(target, app, resolve);
        Resolution r = lastResolution();
        check(r.name.equals("Owned.שלום") && r.type.equals("_gesher._tcp") && r.once, "One-shot request");
        check(r.scope.interfaces().length == 1 && r.scope.interfaces()[0] == 7, "Requested Network scopes the interface");
        expect(IllegalArgumentException.class, () -> manager.resolveService(target, app, resolve));
        byte[] binary = new byte[] {'b', 'i', 'n', '=', 'a', 0, (byte) 0xff};
        r.callback.updated(result(txt(binary, b("flag"), b("flag=1"), b("Path=/x"), b("empty="), b("Dup=first"), b("dup=second"),
                b("nul\u0001key=x"), b("=novalue"))));
        check(resolve.events.isEmpty(), "Asynchronous dispatch");
        service.drain(); app.drain();
        check(resolve.events.equals(List.of("resolved")), "Resolved once");
        NsdServiceInfo v = resolve.value;
        check(v.getServiceName().equals("Owned.שלום") && v.getServiceType().equals("._gesher._tcp"),
                "Resolved name and leading-dot type");
        check(v.getPort() == 4242 && "host".equals(v.getHostname()), "Port and hostname without .local");
        check(Arrays.equals(v.getAttributes().get("bin"), new byte[] {'a', 0, (byte) 0xff}), "Binary TXT value exact");
        check(v.getAttributes().containsKey("flag") && v.getAttributes().get("flag") == null, "Boolean attribute null");
        check(v.getAttributes().get("empty") != null && v.getAttributes().get("empty").length == 0, "key= is empty");
        check(v.getAttributes().size() == 5, "Duplicate, invalid and empty keys follow NsdService " + v.getAttributes().keySet());
        byte[] dup = v.getAttributes().get("dup");
        check(Arrays.equals(dup, b("first")), "First duplicate value kept");
        check(Arrays.equals(v.getAttributes().get("path"), b("/x")) && !v.getAttributes().containsKey("Path"),
                "Keys are lower-cased (Path=/x is path)");
        check(v.getAttributes().get("flag") == null, "A bare first occurrence wins over a later flag=1");
        check(v.getHostAddresses().size() == 2 && v.getHost().equals(InetAddress.getByName("192.168.7.9")), "Addresses");
        check(v.getNetwork().equals(new Network(107)), "Actual network");
        check(v.getExpirationTime().getEpochSecond() == 1_700_000_123L, "SRV expiration, second precision");
        expect(IllegalArgumentException.class, () -> manager.stopServiceResolution(resolve));
        r.callback.stopped(); service.drain(); app.drain();
        check(resolve.events.size() == 1, "No callback after the terminal result");

        Resolve stopping = new Resolve();
        manager.resolveService(info("x", "_gesher._tcp", 0), app, stopping);
        Resolution s = lastResolution();
        check(s.scope.interfaces().length == 2, "Unbound resolution uses every interface");
        manager.stopServiceResolution(stopping);
        manager.stopServiceResolution(stopping);
        check(s.stops == 1, "Repeated stop coalesces");
        s.callback.updated(result(txt()));
        s.callback.stopped();
        service.drain(); app.drain();
        check(stopping.events.equals(List.of("resolved")), "A result racing with stop is the only terminal");
        Resolve stopped = new Resolve();
        NsdServiceInfo stoppedTarget = info("y", "_gesher._tcp", 0);
        manager.resolveService(stoppedTarget, app, stopped);
        manager.stopServiceResolution(stopped);
        lastResolution().callback.stopped(); service.drain(); app.drain();
        check(stopped.events.equals(List.of("stopped")) && stopped.value.getServiceName().equals("y"),
                "onResolutionStopped with the request");
        manager.resolveService(stoppedTarget, app, stopped);
        check(lastResolution() != resolutions.get(resolutions.size() - 2), "Listener reusable after stop");
        lastResolution().callback.failed(0); service.drain(); app.drain();
        check(stopped.events.get(1).equals("failed 0"), "Backend failure reported");
        Resolve badType = new Resolve();
        int before = resolutions.size();
        manager.resolveService(info("z", "not-a-type", 0), app, badType);
        service.drain(); app.drain();
        check(badType.events.equals(List.of("failed 0")) && resolutions.size() == before, "Invalid type fails, no request");
        expect(IllegalArgumentException.class, () -> manager.stopServiceResolution(new Resolve()));
        expect(IllegalArgumentException.class, () -> manager.resolveService(info("", "_gesher._tcp", 0), app, new Resolve()));
        expect(NullPointerException.class, () -> manager.resolveService(info("a", "_gesher._tcp", 0), null, new Resolve()));

        // --- service-info subscription ---
        Subscription sub = new Subscription();
        manager.registerServiceInfoCallback(info("Owned.שלום", "_gesher._tcp", 0), app, sub);
        Resolution w = lastResolution();
        check(!w.once, "Subscription is continuous");
        w.callback.updated(result(txt(b("v=1"))));
        w.callback.updated(result(txt(b("v=2"))));
        w.callback.lost();
        service.drain(); app.drain();
        check(sub.events.equals(List.of("updated", "updated", "lost")), "Updates and loss in order");
        check(sub.value.getServiceType().equals("_gesher._tcp"), "Updated type has no dots added");
        check(Arrays.equals(sub.value.getAttributes().get("v"), b("2")), "Latest TXT");
        manager.unregisterServiceInfoCallback(sub);
        check(w.stops == 1, "Unregister stops the subscription");
        w.callback.updated(result(txt(b("v=3"))));
        w.callback.stopped();
        service.drain(); app.drain();
        check(sub.events.equals(List.of("updated", "updated", "lost", "updated", "unregistered")),
                "Queued update precedes the single unregistered callback");
        w.callback.updated(result(txt(b("v=4")))); service.drain(); app.drain();
        check(sub.events.size() == 5, "Nothing after unregistered");
        expect(IllegalArgumentException.class, () -> manager.unregisterServiceInfoCallback(sub));
        Subscription badSub = new Subscription();
        manager.registerServiceInfoCallback(info("a", "_bad", 0), app, badSub);
        service.drain(); app.drain();
        check(badSub.events.equals(List.of("failed " + NsdManager.FAILURE_BAD_PARAMETERS)), "Bad type: FAILURE_BAD_PARAMETERS");

        // --- registration ---
        Register reg = new Register();
        NsdServiceInfo service1 = info("Printer", "_gesher._tcp", 631);
        service1.setAttribute("flag", (String) null);
        service1.setAttribute("name", "שלום");
        manager.registerService(service1, NsdManager.PROTOCOL_DNS_SD, app, reg);
        Registration g = lastRegistration();
        check(g.request.name.equals("Printer") && g.request.type.equals("_gesher._tcp") && g.request.port == 631
                && g.request.ifIndex == 0, "Registration request");
        List<String> keys = Arrays.asList(g.request.keys);
        check(keys.size() == 2 && g.request.values[keys.indexOf("flag")] == null
                && g.request.values[keys.indexOf("name")].equals("שלום"), "TXT properties");
        expect(IllegalArgumentException.class, () -> manager.registerService(service1, 1, app, reg));
        g.callback.registered("Printer(1)");
        service.drain(); app.drain();
        check(reg.events.equals(List.of("registered")) && reg.value.getServiceName().equals("Printer(1)")
                && reg.value.getServiceType() == null, "Registered with the name Windows selected");
        manager.unregisterService(reg);
        manager.unregisterService(reg);
        check(g.unregisters == 1, "Unregister coalesces");
        g.callback.unregistered();
        service.drain(); app.drain();
        check(reg.events.equals(List.of("registered", "unregistered")) && reg.value.getServiceName().equals("Printer"),
                "Unregistered with the request");
        expect(IllegalArgumentException.class, () -> manager.unregisterService(reg));
        manager.registerService(service1, 1, app, reg);
        lastRegistration().callback.failed(0);
        service.drain(); app.drain();
        check(reg.events.get(2).equals("failed 0") && reg.value.getPort() == 631, "Registration failure with the request");

        // A subtype update cannot be published: terminal failure, listener retired,
        // the advertisement withdrawn (AOSP REGISTER_SERVICE_FAILED).
        Register updated = new Register();
        manager.registerService(info("Upd", "_gesher._tcp", 7), 1, app, updated);
        Registration updReg = lastRegistration();
        updReg.callback.registered("Upd");
        service.drain(); app.drain();
        NsdServiceInfo withSubtype = info("Upd", "_gesher._tcp", 7);
        withSubtype.setSubtypes(Set.of("_printer"));
        manager.registerService(new AdvertisingRequest.Builder(withSubtype)
                .setFlags(AdvertisingRequest.NSD_ADVERTISING_UPDATE_ONLY).build(), app, updated);
        service.drain(); app.drain();
        check(updated.events.equals(List.of("registered", "failed 0")), "Update failure is delivered once");
        check(updReg.unregisters == 1, "The unreachable advertisement is withdrawn");
        updReg.callback.unregistered(); service.drain(); app.drain();
        check(updated.events.size() == 2, "Nothing after the terminal update failure");
        expect(IllegalArgumentException.class, () -> manager.unregisterService(updated));

        // NsdServiceInfo's 1300-byte attribute budget applies to resolved TXT.
        Resolve big = new Resolve();
        manager.resolveService(info("big", "_gesher._tcp", 0), app, big);
        byte[][] entries = new byte[6][];
        for (int n = 0; n < 6; n++) {
            byte[] e = new byte[243];
            Arrays.fill(e, (byte) 'v');
            e[0] = 'k'; e[1] = (byte) ('0' + n); e[2] = '=';
            entries[n] = e;
        }
        lastResolution().callback.updated(result(txt(entries)));
        service.drain(); app.drain();
        check(big.value.getAttributes().size() == 5 && !big.value.getAttributes().containsKey("k5"),
                "Attributes past 1300 bytes are skipped as NsdService does");
        check(big.value.getAttributes().get("k0").length == 240, "A 242-byte TXT entry is kept whole");

        // Requests Windows cannot publish exactly fail before reaching Windows.
        int count = registrations.size();
        NsdServiceInfo empty = info("E", "_gesher._tcp", 1); empty.setAttribute("e", "");
        NsdServiceInfo bin = info("B", "_gesher._tcp", 1); bin.setAttribute("b", new byte[] {(byte) 0xff});
        NsdServiceInfo nul = info("N", "_gesher._tcp", 1); nul.setAttribute("n", new byte[] {'a', 0});
        NsdServiceInfo dotted = info("a.b", "_gesher._tcp", 1);
        NsdServiceInfo subtyped = info("S", "_gesher._tcp", 1); subtyped.setSubtypes(Set.of("_printer"));
        NsdServiceInfo legacy = info("L", "_printer._gesher._tcp", 1);
        NsdServiceInfo upper = info("Café", "_gesher._tcp", 1);
        for (NsdServiceInfo unsupported : List.of(empty, bin, nul, dotted, subtyped, legacy, upper)) {
            Register listener = new Register();
            manager.registerService(unsupported, 1, app, listener);
            service.drain(); app.drain();
            check(listener.events.equals(List.of("failed 0")), "Unpublishable registration fails: " + unsupported.getServiceName());
        }
        Register ttl = new Register();
        manager.registerService(new AdvertisingRequest.Builder(info("T", "_gesher._tcp", 1))
                .setTtl(Duration.ofSeconds(30)).build(), app, ttl);
        service.drain(); app.drain();
        check(ttl.events.equals(List.of("failed 0")), "Custom TTL is not published differently");
        check(registrations.size() == count, "None of them reached Windows");
        Register skip = new Register();
        manager.registerService(new AdvertisingRequest.Builder(info("Q", "_gesher._tcp", 9))
                .setFlags(AdvertisingRequest.FLAG_SKIP_PROBING).build(), app, skip);
        check(registrations.size() == count + 1, "Skip-probing request reaches Windows (it probes anyway)");
        Register bound = new Register();
        NsdServiceInfo onNetwork = info("Net", "_gesher._tcp", 9);
        onNetwork.setNetwork(new Network(111));
        manager.registerService(onNetwork, 1, app, bound);
        check(lastRegistration().request.ifIndex == 11, "Network-bound registration uses its interface");
        Register absent = new Register();
        NsdServiceInfo gone = info("Gone", "_gesher._tcp", 9);
        gone.setNetwork(new Network(199));
        manager.registerService(gone, 1, app, absent);
        service.drain(); app.drain();
        check(absent.events.equals(List.of("failed 0")), "Absent network never falls back");
        Register longName = new Register();
        manager.registerService(info("a".repeat(70), "_gesher._tcp", 9), 1, app, longName);
        check(lastRegistration().request.name.length() == 63, "Name cut to 63 bytes as Android does");
        manager.registerService(info("café שלום", "_gesher._tcp", 9), 1, app, new Register());
        check(lastRegistration().request.name.equals("café שלום"), "Lower-case Unicode name is published");
        manager.registerService(info("Printer 2", "_gesher._tcp", 9), 1, app, new Register());
        check(lastRegistration().request.name.equals("Printer 2"), "ASCII name keeps its case");
        expect(IllegalArgumentException.class, () -> manager.registerService(info("p", "_gesher._tcp", 0), 1, app, new Register()));
        expect(IllegalArgumentException.class, () -> manager.registerService(info(null, "_gesher._tcp", 5), 1, app, new Register()));
        expect(IllegalArgumentException.class, () -> manager.registerService(info("p", "_gesher._tcp", -1), 1, app, new Register()));
        expect(IllegalArgumentException.class, () -> manager.registerService(info("p", "_gesher._tcp", 5), 2, app, new Register()));

        // Executor rejection cancels the registration.
        Register rejected = new Register();
        manager.registerService(info("R", "_gesher._tcp", 5), 1, app, rejected);
        Registration rr = lastRegistration();
        rr.callback.registered("R");
        app.reject = true;
        expect(RejectedExecutionException.class, service::drain);
        app.reject = false;
        check(rr.unregisters == 1, "Rejected executor unregisters");

        // Shared listener identity and the per-manager limit.
        class Both extends Resolve implements NsdManager.DiscoveryListener {
            public void onStartDiscoveryFailed(String t, int e) {}
            public void onStopDiscoveryFailed(String t, int e) {}
            public void onDiscoveryStarted(String t) {}
            public void onDiscoveryStopped(String t) {}
            public void onServiceFound(NsdServiceInfo i) {}
            public void onServiceLost(NsdServiceInfo i) {}
        }
        Both both = new Both();
        manager.resolveService(info("i", "_gesher._tcp", 0), app, both);
        expect(IllegalArgumentException.class, () -> manager.discoverServices("_gesher._tcp", 1, (Network) null, app, both));
        NsdManager capped = c.newInstance(null, service, new Browse(),
                (WindowsNsdResolver.Factory) (name, type, scope, once, callback) -> () -> {},
                (WindowsNsdRegistration.Factory) (request, callback) -> () -> {});
        for (int n = 0; n < 200; n++) capped.resolveService(info("c" + n, "_gesher._tcp", 0), app, new Resolve());
        Register over = new Register();
        capped.registerService(info("over", "_gesher._tcp", 5), 1, app, over);
        service.drain(); app.drain();
        check(over.events.equals(List.of("failed " + NsdManager.FAILURE_MAX_LIMIT)), "Limit shared by all request kinds");
        Field operations = NsdManager.class.getDeclaredField("mOperations");
        operations.setAccessible(true);
        check(((java.util.Map<?, ?>) operations.get(capped)).size() == 200, "Limit failure releases its listener");
        System.out.println("NsdResolveContractTest all passed: " + checks);
    }
}
