/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import com.sun.net.httpserver.HttpExchange;
import com.sun.net.httpserver.HttpsConfigurator;
import com.sun.net.httpserver.HttpsServer;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.KeyStore;
import java.util.ArrayList;
import java.util.Collection;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;
import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import javax.net.ssl.TrustManagerFactory;

/**
 * Production App Links verifier and domain verification state (AppLinkVerifier,
 * DomainVerifications, PasskeyJson) on a host JVM. Statement lists come from a local HTTPS
 * server whose certificate only this test trusts: the test's connector maps each verified
 * host to a path on 127.0.0.1. Packages, the clock of retries and verification results of
 * the state tests are explicit fixtures; production trusts neither this server nor its key.
 */
public final class AppLinksContracts {
    private static final String PKG = "com.example.links", OTHER = "com.example.other";
    private static final String A = fingerprint('A'), B = fingerprint('B'), C = fingerprint('C');
    private static int checks;

    private static String fingerprint(char c) {
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < 32; i++) {
            if (i > 0) out.append(':');
            out.append(c).append(c);
        }
        return out.toString();
    }

    private static void check(boolean condition, String name) {
        if (!condition) throw new AssertionError(name);
        checks++;
    }

    private static <T> void equal(T expected, T actual, String name) {
        if (!java.util.Objects.equals(expected, actual)) {
            throw new AssertionError(name + ": expected " + expected + ", got " + actual);
        }
        checks++;
    }

    // ---- Local HTTPS statement lists ------------------------------------------------

    private static final Map<String, AtomicInteger> HITS = new ConcurrentHashMap<>();

    private static String statement(String relation, String pkg, String... fingerprints) {
        StringBuilder list = new StringBuilder();
        for (String fingerprint : fingerprints) {
            if (list.length() > 0) list.append(',');
            list.append('"').append(fingerprint).append('"');
        }
        return "{\"relation\":[\"" + relation + "\"],\"target\":{\"namespace\":\"android_app\","
                + "\"package_name\":\"" + pkg + "\",\"sha256_cert_fingerprints\":[" + list + "]}}";
    }

    private static void respond(HttpExchange exchange, int status, String type, byte[] body)
            throws IOException {
        if (type != null) exchange.getResponseHeaders().set("Content-Type", type);
        exchange.sendResponseHeaders(status, body.length == 0 ? -1 : body.length);
        try (OutputStream out = exchange.getResponseBody()) { out.write(body); }
    }

    private static void serve(HttpExchange exchange) throws IOException {
        String path = exchange.getRequestURI().getPath();
        String host = path.substring(1, path.indexOf('/', 1));
        HITS.computeIfAbsent(host, ignored -> new AtomicInteger()).incrementAndGet();
        if (!path.endsWith("/.well-known/assetlinks.json")) {
            respond(exchange, 404, "text/plain", new byte[0]);
            return;
        }
        String handle = AppLinkVerifier.RELATION;
        byte[] json;
        switch (host) {
            case "ok.test", "wild.test", "xn--bcher-kva.test" -> json = ("[" + statement(handle, PKG, A, B) + "]").getBytes(StandardCharsets.UTF_8);
            case "split.test" -> json = ("[" + statement(handle, PKG, A) + "," + statement(handle, PKG, B) + "]")
                    .getBytes(StandardCharsets.UTF_8);
            case "only-a.test" -> json = ("[" + statement(handle, PKG, A) + "]").getBytes(StandardCharsets.UTF_8);
            case "lower.test" -> json = ("[" + statement(handle, PKG, A.toLowerCase(), B.toLowerCase()) + "]")
                    .getBytes(StandardCharsets.UTF_8);
            case "other-package.test" -> json = ("[" + statement(handle, OTHER, A, B) + "]").getBytes(StandardCharsets.UTF_8);
            case "other-relation.test" -> json = ("[" + statement("delegate_permission/common.get_login_creds", PKG, A, B)
                    + "]").getBytes(StandardCharsets.UTF_8);
            case "redirect.test" -> {
                exchange.getResponseHeaders().set("Location", "/ok.test/.well-known/assetlinks.json");
                respond(exchange, 301, "text/plain", new byte[0]);
                return;
            }
            case "missing.test" -> {
                respond(exchange, 404, "text/plain", new byte[0]);
                return;
            }
            case "server-error.test" -> {
                respond(exchange, 503, "text/plain", new byte[0]);
                return;
            }
            case "html.test" -> {
                respond(exchange, 200, "text/html", ("[" + statement(handle, PKG, A, B) + "]").getBytes(StandardCharsets.UTF_8));
                return;
            }
            case "big.test" -> {
                byte[] big = new byte[AppLinkVerifier.MAX_BYTES + 1];
                java.util.Arrays.fill(big, (byte) ' ');
                big[0] = '[';
                big[big.length - 1] = ']';
                respond(exchange, 200, "application/json", big);
                return;
            }
            case "malformed.test" -> json = "[{".getBytes(StandardCharsets.UTF_8);
            case "bom.test" -> json = ("\uFEFF[" + statement(handle, PKG, A, B) + "]").getBytes(StandardCharsets.UTF_8);
            case "slow.test" -> {
                try { Thread.sleep(AppLinkVerifier.READ_TIMEOUT_MS + 2000L); }
                catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); }
                json = ("[" + statement(handle, PKG, A, B) + "]").getBytes(StandardCharsets.UTF_8);
            }
            default -> {
                respond(exchange, 404, "text/plain", new byte[0]);
                return;
            }
        }
        respond(exchange, 200, "application/json; charset=utf-8", json);
    }

    private static int hits(String host) {
        AtomicInteger count = HITS.get(host);
        return count == null ? 0 : count.get();
    }

    private static final InetAddress LOOPBACK = InetAddress.getLoopbackAddress();

    private static AppLinkVerifier.Connector toServer(int port, SSLContext tls, List<String> requested) {
        return url -> {
            requested.add(url.toString());
            HttpsURLConnection connection = (HttpsURLConnection) new URL("https", "127.0.0.1", port,
                    "/" + url.getHost() + url.getPath()).openConnection();
            connection.setSSLSocketFactory(tls.getSocketFactory());
            return connection;
        };
    }

    /** A TLS server that sends a status line and then one header byte every 300 ms, forever. */
    private static ServerSocket dripping(SSLContext tls) throws IOException {
        javax.net.ssl.SSLServerSocket socket = (javax.net.ssl.SSLServerSocket)
                tls.getServerSocketFactory().createServerSocket(0, 8, LOOPBACK);
        Thread acceptor = new Thread(() -> {
            while (!socket.isClosed()) {
                try {
                    java.net.Socket client = socket.accept();
                    Thread drip = new Thread(() -> {
                        try (client) {
                            InputStream in = client.getInputStream();
                            byte[] request = new byte[4096];
                            in.read(request);
                            OutputStream out = client.getOutputStream();
                            out.write("HTTP/1.1 200 OK\r\nX-Drip: ".getBytes(StandardCharsets.US_ASCII));
                            out.flush();
                            for (int i = 0; i < 400; i++) {
                                Thread.sleep(300);
                                out.write('a');
                                out.flush();
                            }
                        } catch (Exception closed) {
                            // The verifier's watchdog disconnected.
                        }
                    }, "drip-fixture");
                    drip.setDaemon(true);
                    drip.start();
                } catch (IOException closed) {
                    return;
                }
            }
        }, "drip-acceptor");
        acceptor.setDaemon(true);
        acceptor.start();
        return socket;
    }

    private static void verifier(File keystore, char[] password) throws Exception {
        KeyStore store = KeyStore.getInstance("PKCS12");
        try (InputStream in = new FileInputStream(keystore)) { store.load(in, password); }
        KeyManagerFactory keys = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
        keys.init(store, password);
        TrustManagerFactory trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        trust.init(store);
        SSLContext tls = SSLContext.getInstance("TLS");
        tls.init(keys.getKeyManagers(), trust.getTrustManagers(), null);
        HttpsServer server = HttpsServer.create(new InetSocketAddress("127.0.0.1", 0), 0);
        server.setHttpsConfigurator(new HttpsConfigurator(tls));
        server.setExecutor(java.util.concurrent.Executors.newCachedThreadPool(runnable -> {
            Thread thread = new Thread(runnable, "assetlinks-fixture");
            thread.setDaemon(true);
            return thread;
        }));
        server.createContext("/", AppLinksContracts::serve);
        server.start();
        int port = server.getAddress().getPort();
        List<String> requested = new ArrayList<>();
        // The fixture server is on loopback: only this test's address policy admits it.
        AppLinkVerifier.Resolver local = host -> new InetAddress[]{LOOPBACK};
        AppLinkVerifier verifier = new AppLinkVerifier(toServer(port, tls, requested), local,
                address -> address.isLoopbackAddress(), AppLinkVerifier.TOTAL_TIMEOUT_MS);
        try {
            List<String> both = List.of(A, B);
            equal(DomainVerifications.STATE_SUCCESS, verifier.verify("ok.test", PKG, both), "granted package and signers");
            equal("https://ok.test/.well-known/assetlinks.json", requested.get(0), "only the host's well-known HTTPS file");
            equal(DomainVerifications.STATE_SUCCESS, verifier.verify("split.test", PKG, both), "signers granted by separate statements");
            equal(DomainVerifications.STATE_SUCCESS, verifier.verify("lower.test", PKG, both), "fingerprints compare case-insensitively");
            equal(DomainVerifications.STATE_SUCCESS, verifier.verify("only-a.test", PKG, List.of(A)), "single granted signer");
            equal(DomainVerifications.STATE_NOT_GRANTED, verifier.verify("only-a.test", PKG, both),
                    "every current signer must be granted");
            equal(DomainVerifications.STATE_NOT_GRANTED, verifier.verify("ok.test", PKG, List.of(C)), "other signer");
            equal(DomainVerifications.STATE_NOT_GRANTED, verifier.verify("other-package.test", PKG, both), "other package");
            equal(DomainVerifications.STATE_NOT_GRANTED, verifier.verify("other-relation.test", PKG, both),
                    "passkey relation does not verify links");
            int okHits = hits("ok.test");
            equal(DomainVerifications.STATE_INVALID_RESPONSE, verifier.verify("redirect.test", PKG, both), "redirect");
            equal(okHits, hits("ok.test"), "redirect target was never fetched");
            equal(DomainVerifications.STATE_INVALID_RESPONSE, verifier.verify("missing.test", PKG, both), "HTTP 404");
            equal(DomainVerifications.STATE_UNREACHABLE, verifier.verify("server-error.test", PKG, both), "HTTP 503 is retried");
            equal(DomainVerifications.STATE_INVALID_RESPONSE, verifier.verify("html.test", PKG, both), "non-JSON content type");
            equal(DomainVerifications.STATE_INVALID_RESPONSE, verifier.verify("big.test", PKG, both), "oversized statement list");
            equal(DomainVerifications.STATE_INVALID_RESPONSE, verifier.verify("malformed.test", PKG, both), "malformed JSON");
            equal(DomainVerifications.STATE_INVALID_RESPONSE, verifier.verify("bom.test", PKG, both),
                    "a byte order mark is not accepted (docs/app-links.md)");
            int wildHits = hits("wild.test");
            equal(DomainVerifications.STATE_SUCCESS, verifier.verify("*.wild.test", PKG, both), "wildcard verified on its root");
            equal(wildHits + 1, hits("wild.test"), "wildcard fetched the root's statement list");
            equal(DomainVerifications.STATE_SUCCESS, verifier.verify("ok.test.", PKG, both), "one trailing dot is the same name");
            equal(DomainVerifications.STATE_SUCCESS, verifier.verify("bücher.test", PKG, both),
                    "an internationalized name is requested in punycode");
            check(requested.get(requested.size() - 1).equals("https://xn--bcher-kva.test/.well-known/assetlinks.json"),
                    "punycode request URL: " + requested.get(requested.size() - 1));
            long started = System.nanoTime();
            equal(DomainVerifications.STATE_UNREACHABLE, verifier.verify("slow.test", PKG, both), "read timeout is retried");
            check((System.nanoTime() - started) / 1_000_000L < AppLinkVerifier.READ_TIMEOUT_MS + 5000L, "read timeout bounded");
            int before = requested.size();
            for (String invalid : List.of("127.0.0.1", "localhost", "a..test", "-a.test", "a.test..", "a_b.test",
                    "user@ok.test", "ok.test:8443", "ok.test/path", "", "[::1]")) {
                equal(DomainVerifications.STATE_NOT_REQUESTED, verifier.verify(invalid, PKG, both), "invalid host " + invalid);
            }
            equal(DomainVerifications.STATE_NOT_REQUESTED, verifier.verify("ok.test", PKG, List.of()), "no signer");
            equal(before, requested.size(), "nothing was requested for them");

            // Production address policy: a name of the user's own network is refused before
            // connecting, and so is a connection that reaches one (DNS rebinding).
            int hitsBefore = hits("ok.test");
            AppLinkVerifier production = new AppLinkVerifier(toServer(port, tls, requested), local,
                    AppLinkVerifier::isPublic, AppLinkVerifier.TOTAL_TIMEOUT_MS);
            int requestsBefore = requested.size();
            equal(DomainVerifications.STATE_NON_PUBLIC_ADDRESS, production.verify("ok.test", PKG, both),
                    "loopback-only name refused");
            equal(requestsBefore, requested.size(), "no connection was opened for it");
            AppLinkVerifier rebinding = new AppLinkVerifier(toServer(port, tls, requested),
                    host -> new InetAddress[]{InetAddress.getByAddress(host, new byte[]{93, (byte) 184, (byte) 215, 14})},
                    AppLinkVerifier::isPublic, AppLinkVerifier.TOTAL_TIMEOUT_MS);
            equal(DomainVerifications.STATE_NON_PUBLIC_ADDRESS, rebinding.verify("ok.test", PKG, both),
                    "a connection that reaches loopback is refused before TLS");
            equal(hitsBefore, hits("ok.test"), "the refused connection sent no request");
            for (String address : List.of("127.0.0.1", "10.1.2.3", "172.16.0.1", "192.168.1.1", "169.254.1.1",
                    "100.64.0.1", "0.0.0.0", "224.0.0.1", "255.255.255.255", "::1", "fe80::1", "fd00::1", "::")) {
                check(!AppLinkVerifier.isPublic(InetAddress.getByName(address)), "non-public " + address);
            }
            for (String address : List.of("93.184.215.14", "8.8.8.8", "2606:4700:4700::1111")) {
                check(AppLinkVerifier.isPublic(InetAddress.getByName(address)), "public " + address);
            }
            // IPv6 transition prefixes reach the IPv4 address they embed.
            for (String address : List.of("64:ff9b::a01:203", "64:ff9b::7f00:1", "64:ff9b:1::5db8:d70e",
                    "2002:c0a8:101::1", "2002:7f00:1::1", "::10.1.2.3", "::127.0.0.1", "2001:0:4136:e378::1",
                    "::ffff:0:a01:203", "100::1", "192.0.2.1", "198.51.100.7", "203.0.113.9")) {
                check(!AppLinkVerifier.isPublic(InetAddress.getByName(address)), "non-public transition address " + address);
            }
            for (String address : List.of("64:ff9b::5db8:d70e", "2002:5db8:d70e::1")) {
                check(AppLinkVerifier.isPublic(InetAddress.getByName(address)), "public transition address " + address);
            }
            // A proxy does not admit a name that resolves here only to the user's network.
            java.net.ProxySelector savedSelector = java.net.ProxySelector.getDefault();
            try {
                java.net.ProxySelector.setDefault(new java.net.ProxySelector() {
                    @Override public List<java.net.Proxy> select(java.net.URI uri) {
                        return List.of(new java.net.Proxy(java.net.Proxy.Type.HTTP,
                                new java.net.InetSocketAddress(InetAddress.getLoopbackAddress(), 9)));
                    }
                    @Override public void connectFailed(java.net.URI uri, java.net.SocketAddress address, IOException failure) { }
                });
                int proxiedBefore = requested.size();
                equal(DomainVerifications.STATE_NON_PUBLIC_ADDRESS, production.verify("ok.test", PKG, both),
                        "a private-only name is refused with a proxy configured");
                equal(proxiedBefore, requested.size(), "nothing was sent to the proxy for it");
            } finally {
                java.net.ProxySelector.setDefault(savedSelector);
            }
        } finally {
            server.stop(0);
        }

        // The whole request is bounded: name resolution and dripped headers alike.
        try (ServerSocket drip = dripping(tls)) {
            AppLinkVerifier bounded = new AppLinkVerifier(url -> {
                HttpsURLConnection connection = (HttpsURLConnection) new URL("https", "127.0.0.1",
                        drip.getLocalPort(), url.getPath()).openConnection();
                connection.setSSLSocketFactory(tls.getSocketFactory());
                return connection;
            }, local, address -> address.isLoopbackAddress(), 3000);
            long started = System.nanoTime();
            equal(DomainVerifications.STATE_UNREACHABLE, bounded.verify("drip.test", PKG, List.of(A)),
                    "dripped headers hit the total deadline");
            long elapsed = (System.nanoTime() - started) / 1_000_000L;
            check(elapsed < 6000, "total deadline enforced by the watchdog: " + elapsed + " ms");
        }
        AppLinkVerifier slowName = new AppLinkVerifier(url -> {
            throw new AssertionError("connected before the name resolved");
        }, host -> {
            try { Thread.sleep(20_000); } catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); }
            return new InetAddress[]{LOOPBACK};
        }, address -> true, 2000);
        long started = System.nanoTime();
        equal(DomainVerifications.STATE_UNREACHABLE, slowName.verify("dns.test", PKG, List.of(A)), "name resolution deadline");
        check((System.nanoTime() - started) / 1_000_000L < 5000, "name resolution bounded");
        AppLinkVerifier unknownName = new AppLinkVerifier(url -> {
            throw new AssertionError("connected without an address");
        }, host -> { throw new java.net.UnknownHostException(host); }, address -> true, 2000);
        equal(DomainVerifications.STATE_UNREACHABLE, unknownName.verify("nx.test", PKG, List.of(A)), "unknown name is retried");

        int closed;
        try (ServerSocket socket = new ServerSocket(0)) { closed = socket.getLocalPort(); }
        AppLinkVerifier refused = new AppLinkVerifier(url -> {
            HttpsURLConnection connection = (HttpsURLConnection) new URL("https", "127.0.0.1", closed,
                    url.getPath()).openConnection();
            connection.setSSLSocketFactory(tls.getSocketFactory());
            return connection;
        }, local, address -> address.isLoopbackAddress(), AppLinkVerifier.TOTAL_TIMEOUT_MS);
        equal(DomainVerifications.STATE_UNREACHABLE, refused.verify("ok.test", PKG, List.of(A)), "connection refused is retried");
        AppLinkVerifier plain = new AppLinkVerifier(url ->
                (HttpURLConnection) new URL("http", "127.0.0.1", closed, url.getPath()).openConnection(),
                local, address -> true, AppLinkVerifier.TOTAL_TIMEOUT_MS);
        equal(DomainVerifications.STATE_INVALID_RESPONSE, plain.verify("ok.test", PKG, List.of(A)), "cleartext is never used");
        AppLinkVerifier untrusted = new AppLinkVerifier(url -> {
            throw new IOException("no route");
        }, local, address -> true, AppLinkVerifier.TOTAL_TIMEOUT_MS);
        equal(DomainVerifications.STATE_UNREACHABLE, untrusted.verify("ok.test", PKG, List.of(A)), "connector failure is retried");
    }

    // ---- Domain verification state ---------------------------------------------------

    private static final class FakePackages implements DomainVerifications.Packages {
        final Map<String, DomainVerifications.Declared> installed = new LinkedHashMap<>();
        int declares;

        Object install(String name, long version, Set<String> web, Set<String> auto, String... signers) {
            return install(name, version, web, auto, List.of(), signers);
        }

        Object install(String name, long version, Set<String> web, Set<String> auto, List<String> lineage,
                String... signers) {
            DomainVerifications.Declared declared = new DomainVerifications.Declared(new Object(), version, web, auto,
                    List.of(signers), lineage);
            installed.put(name, declared);
            return declared.code;
        }

        @Override public Object current(String name) {
            DomainVerifications.Declared declared = installed.get(name);
            return declared == null ? null : declared.code;
        }

        @Override public DomainVerifications.Declared declare(String name) {
            declares++;
            return installed.get(name);
        }

        @Override public Collection<String> installed() { return new ArrayList<>(installed.keySet()); }
    }

    private static class Script implements DomainVerifications.Verifier {
        final Map<String, Integer> results = new LinkedHashMap<>();
        final List<String> calls = new ArrayList<>();

        @Override public synchronized int verify(String domain, String packageName, List<String> signers) {
            calls.add(packageName + " " + domain + " " + signers);
            Integer result = results.get(domain);
            if (result == null) throw new IllegalStateException("network failure fixture");
            return result;
        }
    }

    /** Scheduled work runs when the test says; delays are recorded, not waited for. */
    private static final class Tasks implements DomainVerifications.Scheduler {
        final List<Runnable> tasks = new ArrayList<>();
        final List<Long> delays = new ArrayList<>();

        @Override public synchronized DomainVerifications.Cancellable schedule(Runnable task, long delaySeconds) {
            tasks.add(task);
            delays.add(delaySeconds);
            return () -> {
                synchronized (this) {
                    int index = tasks.indexOf(task);
                    if (index >= 0) {
                        tasks.remove(index);
                        delays.remove(index);
                    }
                }
            };
        }

        synchronized Runnable next() {
            if (tasks.isEmpty()) return null;
            delays.remove(0);
            return tasks.remove(0);
        }

        /** Runs immediate work only (delay 0), leaving retries waiting. */
        int runReady() {
            int count = 0;
            while (true) {
                Runnable task;
                synchronized (this) {
                    int index = delays.indexOf(0L);
                    if (index < 0) return count;
                    delays.remove(index);
                    task = tasks.remove(index);
                }
                task.run();
                count++;
            }
        }

        int runAll() {
            int count = 0;
            for (Runnable task = next(); task != null && count < 1000; task = next()) {
                task.run();
                count++;
            }
            return count;
        }

        synchronized boolean waitingRetry() { return delays.stream().anyMatch(delay -> delay > 0); }
    }

    private static void state(File work) throws Exception {
        File file = new File(work, "system/domain-verification");
        FakePackages packages = new FakePackages();
        Script script = new Script();
        Tasks tasks = new Tasks();
        Set<String> web = Set.of("example.com", "*.example.org", "plain.example.net");
        Set<String> auto = Set.of("example.com", "*.example.org");
        packages.install(PKG, 1, web, auto, A);
        packages.install(OTHER, 1, Set.of("example.com", "plain.example.net"), Set.of(), B);
        script.results.put("example.com", DomainVerifications.STATE_SUCCESS);
        script.results.put("*.example.org", DomainVerifications.STATE_NOT_GRANTED);

        DomainVerifications dv = new DomainVerifications(packages, script, file, tasks);
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "example.com"), "nothing approved before state is loaded");
        dv.start();
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "example.com"), "nothing approved before verification");
        tasks.runAll();
        equal(2, script.calls.size(), "both autoVerify domains verified, nothing for a package without them");
        check(script.calls.contains(PKG + " example.com [" + A + "]"), "verified with the package's signer");
        equal(DomainVerifications.APPROVAL_VERIFIED, dv.approval(PKG, "example.com"), "verified domain approved");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "a.example.org"), "failed wildcard not approved");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "plain.example.net"), "unverified web domain not approved");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(OTHER, "example.com"), "unverified other package not approved");
        DomainVerifications.Snapshot snapshot = dv.snapshot(PKG);
        UUID id = snapshot.id();
        equal(Map.of("example.com", 1, "*.example.org", DomainVerifications.STATE_NOT_GRANTED), snapshot.verification(),
                "verification states recorded per domain");
        equal(Map.of("example.com", 2, "*.example.org", 0, "plain.example.net", 0), snapshot.user(), "user state per web domain");
        check(snapshot.linkHandlingAllowed(), "link handling allowed by default");
        equal(List.of(PKG), dv.verifiablePackages(), "only packages with autoVerify domains are verifiable");
        equal(List.of(new DomainVerifications.Owner(PKG, false)), dv.owners("example.com"), "verified owner is not overrideable");
        check(Files.readString(file.toPath()).startsWith("gesher-domain-verification 1\n"), "state written durably");
        check(!Files.readString(file.toPath()).contains(OTHER), "a package without state is not written");

        // Selections and their conflicts.
        equal(DomainVerifications.ERROR_DOMAIN_SET_ID_INVALID, dv.setSelection(UUID.randomUUID(), Set.of("example.com"), true),
                "unknown domain set ID");
        equal(DomainVerifications.ERROR_UNKNOWN_DOMAIN, dv.setSelection(id, Set.of("undeclared.example"), true), "undeclared domain");
        equal(DomainVerifications.STATUS_OK, dv.setSelection(id, Set.of("plain.example.net"), true), "user selects a domain");
        equal(DomainVerifications.APPROVAL_SELECTION, dv.approval(PKG, "plain.example.net"), "selected domain approved");
        UUID otherId = dv.snapshot(OTHER).id();
        equal(DomainVerifications.ERROR_UNABLE_TO_APPROVE, dv.setSelection(otherId, Set.of("example.com"), true),
                "a domain another app verified cannot be selected");
        equal(DomainVerifications.STATUS_OK, dv.setSelection(otherId, Set.of("plain.example.net"), true), "selection moves");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "plain.example.net"), "previous selection revoked");
        equal(List.of(new DomainVerifications.Owner(OTHER, true)), dv.owners("plain.example.net"), "selected owner is overrideable");
        equal(DomainVerifications.STATUS_OK, dv.setSelection(otherId, Set.of("plain.example.net"), false), "selection removed");
        equal(List.of(), dv.owners("plain.example.net"), "no owner after deselection");
        equal(DomainVerifications.STATUS_OK, dv.setSelection(id, Set.of("plain.example.net"), true), "selection restored");

        // "Open supported links" off withdraws every approval.
        check(dv.setLinkHandlingAllowed(PKG, false), "link handling preference stored");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "example.com"), "verified domain withdrawn by the user");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "plain.example.net"), "selected domain withdrawn by the user");
        check(!dv.setLinkHandlingAllowed("absent.package", true), "absent package has no preference");

        // Restart: the durable state returns and applies as soon as start() has re-checked
        // the install record, before any network work.
        script.calls.clear();
        tasks.tasks.clear();
        tasks.delays.clear();
        DomainVerifications restarted = new DomainVerifications(packages, script, file, tasks);
        restarted.start();
        equal(List.of(), script.calls, "start re-checks install records without a request");
        snapshot = restarted.snapshot(PKG);
        equal(id, snapshot.id(), "the same installation keeps its domain set ID");
        check(!snapshot.linkHandlingAllowed(), "link handling preference survives a restart");
        check(restarted.setLinkHandlingAllowed(PKG, true), "link handling allowed again");
        equal(DomainVerifications.APPROVAL_VERIFIED, restarted.approval(PKG, "example.com"),
                "restored verification applies immediately after start");
        equal(DomainVerifications.APPROVAL_SELECTION, restarted.approval(PKG, "plain.example.net"), "selection survives a restart");
        tasks.runAll();
        equal(List.of(PKG + " *.example.org [" + A + "]"), script.calls, "a boot retries only unverified domains");
        dv = restarted;

        // Update by the same signer: no approval until the new record is reconciled, which
        // packageChanged does at once; prior verification stays while the host is
        // unreachable, then a definitive answer wins.
        packages.install(PKG, 2, web, auto, A);
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "example.com"), "a replaced record borrows nothing");
        script.calls.clear();
        script.results.remove("example.com");
        dv.packageChanged(PKG);
        equal(DomainVerifications.APPROVAL_VERIFIED, dv.approval(PKG, "example.com"),
                "the update is reconciled synchronously, keeping the same signer's verification");
        tasks.runReady();
        check(script.calls.size() == 2, "update re-verifies every autoVerify domain: " + script.calls);
        check(tasks.waitingRetry(), "an unreachable host waits for a retry");
        snapshot = dv.snapshot(PKG);
        check(!id.equals(snapshot.id()), "an update changes the domain set ID");
        id = snapshot.id();
        equal(DomainVerifications.APPROVAL_VERIFIED, dv.approval(PKG, "example.com"),
                "unreachable host does not revoke the same signer's verification");
        equal(DomainVerifications.APPROVAL_SELECTION, dv.approval(PKG, "plain.example.net"), "selection kept across same-signer update");

        // Another update while that retry waits is not dropped: the retry is withdrawn and
        // the new record verified now.
        script.results.put("example.com", DomainVerifications.STATE_NOT_GRANTED);
        packages.install(PKG, 3, web, auto, A);
        script.calls.clear();
        dv.packageChanged(PKG);
        check(!tasks.waitingRetry(), "the old record's waiting retry was withdrawn");
        tasks.runReady();
        check(script.calls.contains(PKG + " example.com [" + A + "]"), "the update was verified at once, not after the retry delay");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "example.com"), "statement removed: verification revoked");
        equal(DomainVerifications.STATE_NOT_GRANTED, (int) dv.snapshot(PKG).verification().get("example.com"), "revocation recorded");

        // A proof-of-rotation update (the new certificate's lineage contains the old one)
        // continues the publisher: user choices stay and the domains are verified again.
        script.results.put("example.com", DomainVerifications.STATE_SUCCESS);
        packages.install(PKG, 4, web, auto, A);
        dv.packageChanged(PKG);
        tasks.runAll();
        equal(DomainVerifications.APPROVAL_VERIFIED, dv.approval(PKG, "example.com"), "re-verified after the statement returned");
        check(dv.setLinkHandlingAllowed(PKG, false), "user turns link handling off");
        script.calls.clear();
        packages.install(PKG, 5, web, auto, List.of(A, B), B);
        dv.packageChanged(PKG);
        DomainVerifications.Snapshot rotated = dv.snapshot(PKG);
        check(!rotated.linkHandlingAllowed(), "rotation keeps the user's link-handling choice");
        equal(DomainVerifications.DOMAIN_STATE_SELECTED, (int) rotated.user().get("plain.example.net"), "rotation keeps selections");
        equal(DomainVerifications.STATE_SUCCESS, (int) rotated.verification().get("example.com"),
                "rotation keeps verification until the new signer is checked");
        tasks.runAll();
        check(script.calls.contains(PKG + " example.com [" + B + "]"), "rotated signer verified with its own certificate");
        check(dv.setLinkHandlingAllowed(PKG, true), "link handling on again");

        // A signer change without continuity: attestations and choices are discarded.
        script.results.remove("example.com");
        script.calls.clear();
        packages.install(PKG, 6, web, auto, C);
        DomainVerifications.Snapshot changed = dv.snapshot(PKG);
        equal(DomainVerifications.STATE_NO_RESPONSE, (int) changed.verification().get("example.com"),
                "new signer starts unverified");
        equal(0, (int) changed.user().get("plain.example.net"), "new signer loses the user's selection");
        dv.verify(PKG);
        check(script.calls.contains(PKG + " example.com [" + C + "]"), "new signer verified with its own certificate");
        equal(DomainVerifications.STATE_UNREACHABLE, (int) dv.snapshot(PKG).verification().get("example.com"),
                "unreachable host recorded honestly for an unverified domain");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "example.com"), "unreachable is not verified");

        // Retries are bounded.
        tasks.tasks.clear();
        tasks.delays.clear();
        script.calls.clear();
        DomainVerifications bounded = new DomainVerifications(packages, script, new File(work, "bounded"), tasks);
        bounded.start();
        tasks.runAll();
        long attempts = script.calls.stream().filter(call -> call.contains(" example.com ")).count();
        equal((long) (1 + DomainVerifications.RETRY_SECONDS.length), attempts, "one attempt and one per retry delay");
        check(tasks.tasks.isEmpty(), "retries stop after the last delay");

        // Fairness: a package whose hosts never answer cannot hold the others back. Each
        // round takes one domain per package in turn.
        FakePackages many = new FakePackages();
        Set<String> slowHosts = new java.util.TreeSet<>();
        for (int i = 0; i < 20; i++) slowHosts.add("h" + i + ".slow.example");
        many.install("com.example.aaa.slow", 1, slowHosts, slowHosts, A);
        many.install("com.example.zzz.fast", 1, Set.of("fast.example"), Set.of("fast.example"), B);
        Script order = new Script();
        order.results.put("fast.example", DomainVerifications.STATE_SUCCESS);
        Tasks fairTasks = new Tasks();
        DomainVerifications fair = new DomainVerifications(many, order, new File(work, "fair"), fairTasks);
        fair.start();
        fairTasks.runReady();
        int fastIndex = order.calls.indexOf("com.example.zzz.fast fast.example [" + B + "]");
        check(fastIndex >= 0 && fastIndex <= 1, "the second package was verified in the first turn: " + fastIndex);
        equal(DomainVerifications.APPROVAL_VERIFIED, fair.approval("com.example.zzz.fast", "fast.example"),
                "the fast package is approved");

        // Rotation within a package: leading domains whose hosts never answer cannot starve
        // later ones. With a budget of one attempt per round, each round and retry tries
        // the least recently attempted domain.
        FakePackages rotating = new FakePackages();
        Set<String> rotatingHosts = new java.util.TreeSet<>(List.of("a.rot.example", "b.rot.example",
                "c.rot.example", "d.rot.example"));
        rotating.install("com.example.rotating", 1, rotatingHosts, rotatingHosts, A);
        Script rotation = new Script();
        rotation.results.put("d.rot.example", DomainVerifications.STATE_SUCCESS);
        Tasks rotationTasks = new Tasks();
        DomainVerifications roundRobin = new DomainVerifications(rotating, rotation, new File(work, "rotation"), rotationTasks);
        roundRobin.mPackageBudgetNanos = 1;
        roundRobin.start();
        rotationTasks.runAll();
        check(rotation.calls.contains("com.example.rotating d.rot.example [" + A + "]"),
                "a later domain was starved by unanswered earlier ones: " + rotation.calls);
        equal(DomainVerifications.APPROVAL_VERIFIED, roundRobin.approval("com.example.rotating", "d.rot.example"),
                "the answered later domain is approved");
        long retriesScheduled = rotation.calls.size();
        check(retriesScheduled <= 1 + DomainVerifications.RETRY_SECONDS.length,
                "rounds ended more than once each: " + rotation.calls.size() + " attempts");

        // An Error in a verification does not leak workers: later packages still run.
        FakePackages failing = new FakePackages();
        for (int i = 0; i < 6; i++) {
            failing.install("com.example.err" + i, 1, Set.of("e" + i + ".example"), Set.of("e" + i + ".example"), A);
        }
        failing.install("com.example.later", 1, Set.of("later.example"), Set.of("later.example"), B);
        Script erring = new Script() {
            @Override public synchronized int verify(String domain, String packageName, List<String> signers) {
                if (domain.startsWith("e")) throw new AssertionError("verifier Error fixture");
                return super.verify(domain, packageName, signers);
            }
        };
        erring.results.put("later.example", DomainVerifications.STATE_SUCCESS);
        Tasks errorTasks = new Tasks();
        DomainVerifications survivor = new DomainVerifications(failing, erring, new File(work, "errors"), errorTasks);
        survivor.start();
        for (int i = 0; i < 20 && survivor.approval("com.example.later", "later.example") == DomainVerifications.APPROVAL_NONE; i++) {
            try { errorTasks.runReady(); } catch (AssertionError expected) { }
        }
        equal(DomainVerifications.APPROVAL_VERIFIED, survivor.approval("com.example.later", "later.example"),
                "a package after failing verifications was never verified");

        // Uninstall revokes, durably; a stale removal never touches a newer installation.
        Object installedCode = packages.current(PKG);
        packages.installed.remove(PKG);
        dv.packageRemoved(PKG, installedCode);
        equal(DomainVerifications.APPROVAL_NONE, dv.approval(PKG, "example.com"), "uninstalled package has no approval");
        check(dv.snapshot(PKG) == null, "uninstalled package has no state");
        check(!Files.readString(file.toPath()).contains(PKG + " "), "uninstall removed the durable record");
        packages.install(PKG, 7, web, auto, A);
        script.results.put("example.com", DomainVerifications.STATE_SUCCESS);
        check(!id.equals(dv.snapshot(PKG).id()), "a reinstall is a new domain set");
        equal(DomainVerifications.STATE_NO_RESPONSE, (int) dv.snapshot(PKG).verification().get("example.com"),
                "a reinstall starts unverified");
        dv.verify(PKG);
        equal(DomainVerifications.APPROVAL_VERIFIED, dv.approval(PKG, "example.com"), "reinstall verified");
        Object reinstalled = packages.current(PKG);
        dv.packageRemoved(PKG, new Object());
        equal(DomainVerifications.APPROVAL_VERIFIED, dv.approval(PKG, "example.com"),
                "a late removal event for an older installation keeps the current one");
        // A fast uninstall and reinstall before reconciliation: the old state goes.
        Object old = reinstalled;
        packages.install(PKG, 8, web, auto, A);
        dv.packageRemoved(PKG, old);
        equal(DomainVerifications.STATE_NO_RESPONSE, (int) dv.snapshot(PKG).verification().get("example.com"),
                "a fast reinstall does not inherit the removed installation's verification");

        // No verified signer: nothing to ask the network, recorded as not requested.
        packages.install("com.example.unsigned", 1, Set.of("unsigned.example"), Set.of("unsigned.example"));
        script.calls.clear();
        dv.verify("com.example.unsigned");
        equal(List.of(), script.calls, "no request without a verified signer");
        equal(DomainVerifications.STATE_NOT_REQUESTED,
                (int) dv.snapshot("com.example.unsigned").verification().get("unsigned.example"), "not requested state");
        equal(DomainVerifications.APPROVAL_NONE, dv.approval("com.example.unsigned", "unsigned.example"), "unsigned not approved");

        // Status written by a verifier must name declared autoVerify domains.
        UUID unsignedId = dv.snapshot("com.example.unsigned").id();
        equal(DomainVerifications.ERROR_UNKNOWN_DOMAIN, dv.setStatus(unsignedId, Set.of("other.example"), 1), "undeclared status");
        equal(DomainVerifications.ERROR_DOMAIN_SET_ID_INVALID, dv.setStatus(UUID.randomUUID(), Set.of("unsigned.example"), 1),
                "unknown status ID");

        // An internationalized declared domain is stored reversibly in ASCII and survives
        // a restart, and neither it nor any other package's state is lost.
        File idnFile = new File(work, "idn/system/domain-verification");
        FakePackages idnPackages = new FakePackages();
        String idn = "b\u00fccher.example";
        idnPackages.install("com.example.idn", 1, Set.of(idn), Set.of(idn), A);
        idnPackages.install("com.example.choice", 1, Set.of("choice.example"), Set.of(), B);
        Script idnScript = new Script();
        idnScript.results.put(idn, DomainVerifications.STATE_SUCCESS);
        Tasks idnTasks = new Tasks();
        DomainVerifications idnState = new DomainVerifications(idnPackages, idnScript, idnFile, idnTasks);
        idnState.start();
        idnTasks.runAll();
        equal(DomainVerifications.APPROVAL_VERIFIED, idnState.approval("com.example.idn", idn), "IDN domain verified");
        check(idnState.setLinkHandlingAllowed("com.example.choice", false), "link handling off for another package");
        String stored = Files.readString(idnFile.toPath(), java.nio.charset.StandardCharsets.UTF_8);
        check(stored.chars().allMatch(c -> c == '\n' || (c >= ' ' && c <= '~')), "the state file is printable ASCII: " + stored);
        check(stored.contains("verified b%c3%bccher.example 1"), "the IDN domain is stored percent-encoded: " + stored);
        DomainVerifications idnRestarted = new DomainVerifications(idnPackages, idnScript, idnFile, new Tasks());
        idnRestarted.start();
        equal(DomainVerifications.APPROVAL_VERIFIED, idnRestarted.approval("com.example.idn", idn),
                "an IDN domain's verification survives a restart");
        check(!idnRestarted.snapshot("com.example.choice").linkHandlingAllowed(),
                "another package's choice survives a restart next to an IDN domain");

        // A malformed record drops only itself.
        String good = stored;
        Files.writeString(idnFile.toPath(), good + "package com.example.broken not-a-uuid 1 1 -\nverified broken.example 1\n"
                + "package com.example.escape " + java.util.UUID.randomUUID() + " 1 1 -\nverified bad%zz.example 1\n");
        DomainVerifications partial = new DomainVerifications(idnPackages, idnScript, idnFile, new Tasks());
        partial.start();
        equal(DomainVerifications.APPROVAL_VERIFIED, partial.approval("com.example.idn", idn),
                "a malformed record elsewhere keeps this package's verification");
        check(!partial.snapshot("com.example.choice").linkHandlingAllowed(),
                "a malformed record elsewhere keeps the user's choice");
        Files.writeString(idnFile.toPath(), good + good.substring(good.indexOf('\n') + 1));
        DomainVerifications duplicated = new DomainVerifications(idnPackages, idnScript, idnFile, new Tasks());
        duplicated.start();
        equal(DomainVerifications.APPROVAL_NONE, duplicated.approval("com.example.idn", idn),
                "a duplicated record keeps neither copy");

        // Corrupt or foreign state grants nothing and is replaced on the next write.
        Files.writeString(file.toPath(), "gesher-domain-verification 1\npackage " + PKG + " not-a-uuid 1 1 -\n");
        DomainVerifications corrupt = new DomainVerifications(packages, script, file, new Tasks());
        equal(DomainVerifications.APPROVAL_NONE, corrupt.approval(PKG, "example.com"), "corrupt state approves nothing");
        corrupt.verify(PKG);
        equal(DomainVerifications.APPROVAL_VERIFIED, corrupt.approval(PKG, "example.com"), "verification after corrupt state");
        check(Files.readString(file.toPath()).contains("verified example.com 1"), "corrupt state replaced");

        // Transient state (standalone tools) never writes.
        File none = new File(work, "transient");
        DomainVerifications transientState = new DomainVerifications(packages, script, null, new Tasks());
        transientState.start();
        transientState.verify(PKG);
        equal(DomainVerifications.APPROVAL_VERIFIED, transientState.approval(PKG, "example.com"), "transient state verifies");
        check(!none.exists(), "transient state wrote nothing");
    }

    public static void main(String[] args) throws Exception {
        verifier(new File(args[0]), args[1].toCharArray());
        state(new File(args[2]));
        System.out.println("AppLinksContracts all passed: " + checks + " checks");
    }
}
