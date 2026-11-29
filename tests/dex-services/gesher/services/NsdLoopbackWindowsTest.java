/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.net.Network;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import com.gesher.net.WindowsNsd;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.function.BooleanSupplier;

/**
 * Required Windows gate for N46 resolution, subscriptions and registration.
 *
 * <p>Registration: separate registrar processes register through the production
 * NsdManager (Windows DnsServiceRegister); this process browses, resolves and
 * subscribes on the same machine through the production NsdManager, registers the
 * same name to observe Windows' conflict rename, and observes loss after an
 * unregistration and after the registrar process ends abruptly (client death).
 *
 * <p>Binary TXT: an independent raw-wire peer (tests/nsd/windows_peer.py) publishes
 * TXT bytes containing NUL; resolution must return them exactly, and its goodbye
 * must end the subscription. A second physical machine is not part of this gate.
 */
public final class NsdLoopbackWindowsTest {
    private static int checks;
    private static int command;
    private static void check(boolean ok, String text) {
        if (!ok) throw new AssertionError(text);
        checks++;
    }
    private static void await(BooleanSupplier ready, String text, long timeoutMillis) throws Exception {
        long deadline = System.nanoTime() + timeoutMillis * 1_000_000L;
        while (!ready.getAsBoolean()) {
            if (System.nanoTime() >= deadline) throw new AssertionError("Timeout: " + text + " " + diagnostics());
            Thread.sleep(10);
        }
        checks++;
    }
    private static int nativeCount(String method) {
        try {
            Method m = WindowsNsd.class.getDeclaredMethod(method);
            m.setAccessible(true);
            return (Integer) m.invoke(null);
        } catch (Exception e) { throw new AssertionError(e); }
    }
    private static String diagnostics() {
        return "sockets=" + nativeCount("nativeMdnsSockets") + " registrations=" + nativeCount("nativeRegistrations");
    }
    private static String read(Path file) {
        try { return Files.readString(file, StandardCharsets.UTF_8).trim(); } catch (Exception e) { return null; }
    }
    private static void touch(Path file) throws Exception {
        Files.write(file, new byte[0]);
    }
    private static void peer(Path control, String action) throws Exception {
        String serial = Integer.toString(++command);
        Path temporary = control.resolve("command-new");
        Files.write(temporary, (serial + " " + action).getBytes(StandardCharsets.UTF_8));
        Files.move(temporary, control.resolve("command"), StandardCopyOption.REPLACE_EXISTING);
        await(() -> serial.equals(read(control.resolve("ack"))), "peer " + action, 15000);
    }

    static final class Resolve implements NsdManager.ResolveListener {
        final List<String> events = new CopyOnWriteArrayList<>();
        volatile NsdServiceInfo value;
        public void onResolveFailed(NsdServiceInfo info, int code) { events.add("failed " + code); }
        public void onServiceResolved(NsdServiceInfo info) { value = info; events.add("resolved"); }
        public void onResolutionStopped(NsdServiceInfo info) { events.add("stopped"); }
        public void onStopResolutionFailed(NsdServiceInfo info, int code) { events.add("stopfailed " + code); }
    }
    static final class Subscription implements NsdManager.ServiceInfoCallback {
        final List<String> events = new CopyOnWriteArrayList<>();
        volatile NsdServiceInfo value;
        public void onServiceInfoCallbackRegistrationFailed(int code) { events.add("failed " + code); }
        public void onServiceUpdated(NsdServiceInfo info) { value = info; events.add("updated"); }
        public void onServiceLost() { events.add("lost"); }
        public void onServiceInfoCallbackUnregistered() { events.add("unregistered"); }
    }
    static final class Browse implements NsdManager.DiscoveryListener {
        final List<String> found = new CopyOnWriteArrayList<>();
        volatile boolean stopped;
        public void onStartDiscoveryFailed(String t, int e) { found.add("failed " + e); }
        public void onStopDiscoveryFailed(String t, int e) { found.add("stopfailed " + e); }
        public void onDiscoveryStarted(String t) {}
        public void onDiscoveryStopped(String t) { stopped = true; }
        public void onServiceFound(NsdServiceInfo info) { found.add(info.getServiceName()); }
        public void onServiceLost(NsdServiceInfo info) {}
    }
    static final class Register implements NsdManager.RegistrationListener {
        final List<String> events = new CopyOnWriteArrayList<>();
        volatile NsdServiceInfo value;
        public void onRegistrationFailed(NsdServiceInfo info, int code) { events.add("failed " + code); }
        public void onUnregistrationFailed(NsdServiceInfo info, int code) { events.add("unregfailed " + code); }
        public void onServiceRegistered(NsdServiceInfo info) { value = info; events.add("registered"); }
        public void onServiceUnregistered(NsdServiceInfo info) { events.add("unregistered"); }
    }

    /** IPv4 before IPv6; a link-local IPv6 address carries the interface as its scope. */
    private static void addressOrder(List<java.net.InetAddress> addresses, int ifIndex) {
        boolean sawV6 = false;
        for (java.net.InetAddress a : addresses) {
            if (a instanceof java.net.Inet6Address) {
                sawV6 = true;
                java.net.Inet6Address v6 = (java.net.Inet6Address) a;
                if (v6.isLinkLocalAddress()) check(v6.getScopeId() == ifIndex, "Link-local scope id " + a);
                else check(v6.getScopeId() == 0, "Routable IPv6 is not scoped " + a);
            } else {
                check(!sawV6, "IPv4 addresses come before IPv6: " + addresses);
            }
        }
    }

    private static NsdServiceInfo target(String name, String type, Network network) {
        NsdServiceInfo info = new NsdServiceInfo();
        info.setServiceName(name);
        info.setServiceType(type);
        info.setNetwork(network);
        return info;
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 9) {
            throw new IllegalArgumentException("regType regName regPort control interface peerType peerInstance family peerAddress");
        }
        System.loadLibrary("android_runtime");
        String regType = args[0], regName = args[1], peerType = args[5], peerInstance = args[6];
        int regPort = Integer.parseInt(args[2]);
        Path control = Path.of(args[3]);
        int ifIndex = Integer.parseInt(args[4]);
        Network network = new Network(100 + ifIndex);
        int family = Integer.parseInt(args[7]);
        java.net.InetAddress peerAddress = java.net.InetAddress.getByName(args[8].split("%")[0]);
        if (!regType.startsWith("_gr") || !peerType.startsWith("_gs")) throw new IllegalArgumentException("Owned types required");
        NsdManager manager = new NsdManager(null);

        // --- registration in another process; browse, resolve, subscribe here ---
        await(() -> Files.exists(control.resolve("registered-unregister")), "registrar A registered", 30000);
        String selected = read(control.resolve("registered-unregister"));
        check(regName.equals(selected), "No conflict for the first owned registration: " + selected);
        Browse browse = new Browse();
        manager.discoverServices(regType, NsdManager.PROTOCOL_DNS_SD, network, Runnable::run, browse);
        await(() -> browse.found.contains(selected), "the other process's registration is browsed", 20000);
        manager.stopServiceDiscovery(browse);
        await(() -> browse.stopped, "browse stopped", 10000);

        Resolve resolve = new Resolve();
        manager.resolveService(target(selected, regType + ".", network), Runnable::run, resolve);
        await(() -> !resolve.events.isEmpty(), "resolution of the registered service", 20000);
        check(resolve.events.equals(List.of("resolved")), "Resolved: " + resolve.events);
        NsdServiceInfo resolved = resolve.value;
        check(resolved.getServiceName().equals(selected) && resolved.getServiceType().equals("." + regType),
                "Resolved identity " + resolved.getServiceName() + " " + resolved.getServiceType());
        check(resolved.getPort() == regPort, "Registered port " + resolved.getPort());
        check(Arrays.equals(resolved.getAttributes().get("text"), "שלום=1".getBytes(StandardCharsets.UTF_8)),
                "UTF-8 TXT value with '=' is exact");
        check(resolved.getAttributes().containsKey("flag") && resolved.getAttributes().get("flag") == null,
                "Boolean TXT attribute");
        check(!resolved.getHostAddresses().isEmpty(), "Host addresses " + resolved.getHostAddresses());
        addressOrder(resolved.getHostAddresses(), ifIndex);
        System.out.println("Resolved Windows registration addresses: " + resolved.getHostAddresses());
        String computer = System.getenv("COMPUTERNAME");
        // The DNS host name; COMPUTERNAME is its NetBIOS form, cut to 15 characters.
        check(computer == null || resolved.getHostname().toUpperCase(java.util.Locale.ROOT)
                .startsWith(computer.toUpperCase(java.util.Locale.ROOT)),
                "Windows host name " + resolved.getHostname() + " for " + computer);
        check(resolved.getNetwork().equals(network), "Resolved on the requested network");

        Subscription subscription = new Subscription();
        manager.registerServiceInfoCallback(target(selected, regType, network), Runnable::run, subscription);
        await(() -> subscription.events.contains("updated"), "subscription update", 20000);
        check(subscription.value.getPort() == regPort && subscription.value.getServiceType().equals(regType),
                "Subscription value");

        // Conflict: this process registers the same name; Windows renames it.
        Register conflict = new Register();
        NsdServiceInfo same = new NsdServiceInfo();
        same.setServiceName(selected);
        same.setServiceType(regType);
        same.setPort(regPort + 1);
        manager.registerService(same, NsdManager.PROTOCOL_DNS_SD, Runnable::run, conflict);
        await(() -> !conflict.events.isEmpty(), "conflicting registration", 30000);
        check(conflict.events.equals(List.of("registered")), "Conflicting registration: " + conflict.events);
        check(!conflict.value.getServiceName().equals(selected), "Conflict renamed: " + conflict.value.getServiceName());
        System.out.println("Windows conflict rename: " + selected + " -> " + conflict.value.getServiceName());
        manager.unregisterService(conflict);
        await(() -> conflict.events.contains("unregistered"), "renamed registration unregistered", 15000);
        check(conflict.events.size() == 2, "Exactly one unregistration callback");

        // Unregistration in the other process ends the subscription.
        touch(control.resolve("stop-unregister"));
        await(() -> Files.exists(control.resolve("unregistered-unregister")), "registrar A unregistered", 15000);
        await(() -> subscription.events.contains("lost"), "loss after unregistration (unanswered refresh)", 20000);
        manager.unregisterServiceInfoCallback(subscription);
        await(() -> subscription.events.contains("unregistered"), "subscription unregistered", 10000);
        int count = subscription.events.size();

        // Client death: the registrar ends without unregistering; Windows withdraws it.
        await(() -> Files.exists(control.resolve("registered-die")), "registrar B registered", 30000);
        String dying = read(control.resolve("registered-die"));
        Subscription death = new Subscription();
        manager.registerServiceInfoCallback(target(dying, regType, network), Runnable::run, death);
        await(() -> death.events.contains("updated"), "subscription to the dying registrar", 20000);
        touch(control.resolve("die"));
        await(() -> death.events.contains("lost"), "service withdrawn after the registrar is terminated", 20000);
        manager.unregisterServiceInfoCallback(death);
        await(() -> death.events.contains("unregistered"), "death subscription unregistered", 10000);

        // The registrar process ends without unregistering (Gesher's own exit).
        await(() -> Files.exists(control.resolve("registered-exit")), "registrar C registered", 30000);
        String exiting = read(control.resolve("registered-exit"));
        Subscription exit = new Subscription();
        manager.registerServiceInfoCallback(target(exiting, regType, network), Runnable::run, exit);
        await(() -> exit.events.contains("updated"), "subscription to the exiting registrar", 20000);
        touch(control.resolve("exit"));
        await(() -> exit.events.contains("lost"), "service withdrawn after the registrar exits", 20000);
        manager.unregisterServiceInfoCallback(exit);
        await(() -> exit.events.contains("unregistered"), "exit subscription unregistered", 10000);
        check(subscription.events.size() == count, "No callback after unregistered");

        // Independent wire peer: binary TXT and goodbye.
        Path peerControl = control.resolve("peer");
        String longType = peerType.replace("_gs", "_gl");
        peer(peerControl, "announce-long");
        Resolve binary = new Resolve();
        manager.resolveService(target(peerInstance + "-long", longType, network), Runnable::run, binary);
        await(() -> !binary.events.isEmpty(), "peer resolution", 20000);
        check(binary.events.equals(List.of("resolved")), "Peer resolved: " + binary.events);
        byte[] expected = "before\u0000after".getBytes(StandardCharsets.UTF_8);
        check(Arrays.equals(binary.value.getAttributes().get("bin"), expected), "Binary TXT with NUL is byte-exact");
        check(binary.value.getServiceName().equals(peerInstance + "-long"), "Unicode, dot and backslash label");
        check(binary.value.getPort() > 0 && !binary.value.getHostAddresses().isEmpty(), "Peer endpoint");
        List<java.net.InetAddress> peerAddresses = binary.value.getHostAddresses();
        boolean found = false;
        for (java.net.InetAddress a : peerAddresses) {
            found |= Arrays.equals(a.getAddress(), peerAddress.getAddress());
            check(family == 6 ? a instanceof java.net.Inet6Address : a instanceof java.net.Inet4Address,
                    "IPv" + family + " peer address " + a);
        }
        check(found, "The peer's own address " + peerAddress + " in " + peerAddresses);
        addressOrder(peerAddresses, ifIndex);
        System.out.println("Resolved IPv" + family + " peer addresses: " + peerAddresses);
        Subscription peerSubscription = new Subscription();
        manager.registerServiceInfoCallback(target(peerInstance + "-long", longType, network), Runnable::run,
                peerSubscription);
        await(() -> peerSubscription.events.contains("updated"), "peer subscription", 20000);
        peer(peerControl, "goodbye");
        await(() -> peerSubscription.events.contains("lost"), "peer goodbye (then silence) loses the service", 20000);
        manager.unregisterServiceInfoCallback(peerSubscription);
        await(() -> peerSubscription.events.contains("unregistered"), "peer subscription unregistered", 10000);
        Resolve stopped = new Resolve();
        manager.resolveService(target("absent-" + peerInstance, longType, network), Runnable::run, stopped);
        Thread.sleep(300);
        manager.stopServiceResolution(stopped);
        await(() -> stopped.events.equals(List.of("stopped")), "unanswered resolution stops", 10000);
        peer(peerControl, "quit");

        await(() -> nativeCount("nativeMdnsSockets") == 0, "every resolver socket closed", 10000);
        await(() -> nativeCount("nativeRegistrations") == 0, "every registration released", 10000);
        System.out.println("NsdLoopbackWindowsTest all passed: " + checks
                + " production=DnsServiceRegister+mDNS-sockets nativeSockets=0 nativeRegistrations=0");
    }
}
