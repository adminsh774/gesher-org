/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.IDN;
import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Proxy;
import java.net.ProxySelector;
import java.net.Socket;
import java.net.SocketException;
import java.net.URI;
import java.net.URL;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.concurrent.atomic.AtomicBoolean;
import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.SSLSocketFactory;

/**
 * Gesher's App Links verifier (docs/app-links.md): a domain of an {@code autoVerify} intent
 * filter is verified when {@code https://<domain>/.well-known/assetlinks.json} grants
 * {@code delegate_permission/common.handle_all_urls} to the package and every certificate
 * it is signed with now (https://developer.android.com/training/app-links/verify-android-applinks,
 * https://developers.google.com/digital-asset-links/v1/getting-started). A wildcard domain
 * ({@code *.example.com}) is verified on its root, as Android's verifier does; an
 * internationalized name is requested by its ASCII (punycode) form.
 *
 * <p>HTTPS only, through the system server's network stack with Windows' proxy settings
 * and trusted roots (docs/network.md); no redirect is followed; the body is bounded in
 * size and the whole request, from name resolution to the last byte, in time by a watchdog
 * that disconnects. Unlike Android's verifier, which runs on Google's servers, this one runs
 * on the user's PC: it refuses hosts whose addresses are not public internet addresses
 * (loopback, private, link-local, unique-local and similar), checking the address it
 * actually connects to, so an installed app cannot make the system server probe the
 * user's network. Every doubt is a failure, never a verification.
 */
final class AppLinkVerifier implements DomainVerifications.Verifier {
    static final String RELATION = "delegate_permission/common.handle_all_urls";
    static final int CONNECT_TIMEOUT_MS = 10_000;
    static final int READ_TIMEOUT_MS = 10_000;
    static final long TOTAL_TIMEOUT_MS = 30_000;
    static final int MAX_BYTES = 1 << 20;

    /** Opens the connection for a statement list's URL. */
    interface Connector {
        HttpURLConnection open(URL url) throws IOException;
    }

    /** Resolves a host name to its addresses. */
    interface Resolver {
        InetAddress[] resolve(String host) throws IOException;
    }

    /** Which addresses a statement list may be fetched from. */
    interface AddressPolicy {
        boolean allowed(InetAddress address);
    }

    /** The host could not be reached or did not answer in time: retry later. */
    static final class Unreachable extends IOException {
        Unreachable(String message, Throwable cause) { super(message, cause); }
    }

    /** The host's address is not one the system server may contact. */
    static final class NonPublic extends IOException {
        NonPublic(String message) { super(message); }
    }

    private static final class TooLarge extends IOException {
        TooLarge() { super("too large"); }
    }

    private static ScheduledExecutorService sWatchdog;
    private static ExecutorService sResolvers;

    private static synchronized ScheduledExecutorService watchdog() {
        if (sWatchdog == null) {
            ScheduledThreadPoolExecutor executor = new ScheduledThreadPoolExecutor(1, runnable -> {
                Thread thread = new Thread(runnable, "gesher-app-links-deadline");
                thread.setDaemon(true);
                return thread;
            });
            executor.setRemoveOnCancelPolicy(true);
            sWatchdog = executor;
        }
        return sWatchdog;
    }

    private static synchronized ExecutorService resolvers() {
        if (sResolvers == null) {
            sResolvers = Executors.newCachedThreadPool(runnable -> {
                Thread thread = new Thread(runnable, "gesher-app-links-dns");
                thread.setDaemon(true);
                return thread;
            });
        }
        return sResolvers;
    }

    private final Connector mConnector;
    private final Resolver mResolver;
    private final AddressPolicy mPolicy;
    private final long mTotalMs;
    private final int mConnectMs, mReadMs;

    AppLinkVerifier() {
        this(url -> (HttpURLConnection) url.openConnection(), InetAddress::getAllByName,
                AppLinkVerifier::isPublic, TOTAL_TIMEOUT_MS);
    }

    /** For tests only, which serve statement lists from a local HTTPS server. */
    AppLinkVerifier(Connector connector, Resolver resolver, AddressPolicy policy, long totalMs) {
        mConnector = java.util.Objects.requireNonNull(connector);
        mResolver = java.util.Objects.requireNonNull(resolver);
        mPolicy = java.util.Objects.requireNonNull(policy);
        mTotalMs = totalMs;
        mConnectMs = (int) Math.min(CONNECT_TIMEOUT_MS, totalMs);
        mReadMs = (int) Math.min(READ_TIMEOUT_MS, totalMs);
    }

    /** A public internet address: not loopback, private, link-local, unique-local or reserved. */
    static boolean isPublic(InetAddress address) {
        if (address == null || address.isAnyLocalAddress() || address.isLoopbackAddress()
                || address.isLinkLocalAddress() || address.isSiteLocalAddress()
                || address.isMulticastAddress()) {
            return false;
        }
        byte[] b = address.getAddress();
        if (address instanceof Inet4Address) {
            int first = b[0] & 0xff, second = b[1] & 0xff;
            return first != 0                                     // "this network"
                    && !(first == 100 && (second & 0xc0) == 64)   // 100.64/10 shared (CGNAT)
                    && !(first == 192 && second == 0 && (b[2] & 0xff) == 0) // 192.0.0/24
                    && !(first == 198 && (second & 0xfe) == 18)   // 198.18/15 benchmarking
                    && !(first == 192 && second == 0 && (b[2] & 0xff) == 2)     // 192.0.2/24 TEST-NET-1
                    && !(first == 198 && second == 51 && (b[2] & 0xff) == 100)  // 198.51.100/24 TEST-NET-2
                    && !(first == 203 && second == 0 && (b[2] & 0xff) == 113)   // 203.0.113/24 TEST-NET-3
                    && first < 240;                               // 240/4 reserved, broadcast
        }
        if (address instanceof Inet6Address) {
            int first = b[0] & 0xff;
            if ((first & 0xfe) == 0xfc) return false; // fc00::/7 unique local
            if (first == 0x20 && (b[1] & 0xff) == 0x01 && (b[2] & 0xff) == 0x0d && (b[3] & 0xff) == 0xb8) {
                return false; // 2001:db8::/32 documentation
            }
            // Transition prefixes that embed an IPv4 address reach that address: the
            // embedded one must be public too.
            boolean leadingZero = true;
            for (int i = 0; i < 12; i++) leadingZero &= b[i] == 0;
            if (leadingZero) return embedded(b, 12);                 // ::a.b.c.d (IPv4-compatible)
            boolean translated = (b[8] & 0xff) == 0xff && (b[9] & 0xff) == 0xff && b[10] == 0 && b[11] == 0;
            for (int i = 0; i < 8; i++) translated &= b[i] == 0;
            if (translated) return embedded(b, 12);                  // ::ffff:0:a.b.c.d (SIIT)
            boolean discard = (first == 0x01) && b[1] == 0;
            for (int i = 2; i < 8; i++) discard &= b[i] == 0;
            if (discard) return false;                               // 100::/64 discard-only
            if (first == 0x00 && (b[1] & 0xff) == 0x64 && (b[2] & 0xff) == 0xff && (b[3] & 0xff) == 0x9b) {
                if ((b[4] | b[5]) == 0 && (b[6] & 0xff) == 0x00 && (b[7] & 0xff) == 0x01) return false; // 64:ff9b:1::/48 local use
                boolean wellKnown = true;
                for (int i = 4; i < 12; i++) wellKnown &= b[i] == 0;
                return wellKnown && embedded(b, 12);                 // 64:ff9b::/96 NAT64
            }
            if (first == 0x20 && (b[1] & 0xff) == 0x02) return embedded(b, 2); // 2002::/16 6to4
            if (first == 0x20 && (b[1] & 0xff) == 0x01 && b[2] == 0 && b[3] == 0) return false; // 2001::/32 Teredo
            return true;
        }
        return false;
    }

    private static boolean embedded(byte[] address, int offset) {
        try {
            return isPublic(InetAddress.getByAddress(java.util.Arrays.copyOfRange(address, offset, offset + 4)));
        } catch (java.net.UnknownHostException impossible) {
            return false;
        }
    }

    /** A DNS host name of at least two labels (no IP literal, port, user or path). */
    static boolean validHost(String host) {
        if (host == null || host.isEmpty() || host.length() > 253 || host.endsWith(".")) return false;
        String[] labels = host.split("\\.", -1);
        if (labels.length < 2) return false;
        boolean numeric = true;
        for (String label : labels) {
            if (label.isEmpty() || label.length() > 63 || label.startsWith("-") || label.endsWith("-")) {
                return false;
            }
            for (int i = 0; i < label.length(); i++) {
                char c = label.charAt(i);
                boolean digit = c >= '0' && c <= '9';
                if (!digit) numeric = false;
                if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !digit && c != '-') return false;
            }
        }
        return !numeric;
    }

    /**
     * The name to request for a declared domain: the wildcard's root, without one trailing
     * dot, in ASCII (IDNA punycode) and lower case; null when it is not a DNS host name.
     */
    static String requestHost(String domain) {
        if (domain == null) return null;
        String host = domain.startsWith("*.") ? domain.substring(2) : domain;
        if (host.endsWith(".")) host = host.substring(0, host.length() - 1);
        try {
            host = IDN.toASCII(host, IDN.USE_STD3_ASCII_RULES);
        } catch (IllegalArgumentException invalid) {
            return null;
        }
        host = host.toLowerCase(Locale.ROOT);
        return validHost(host) ? host : null;
    }

    @Override
    public int verify(String domain, String packageName, List<String> signers) {
        String host = requestHost(domain);
        if (host == null || packageName == null || signers == null || signers.isEmpty()) {
            return DomainVerifications.STATE_NOT_REQUESTED;
        }
        String statements;
        try {
            statements = fetch(host);
        } catch (NonPublic refused) {
            System.err.println("gesher app-links: " + host + " refused: " + refused.getMessage());
            return DomainVerifications.STATE_NON_PUBLIC_ADDRESS;
        } catch (Unreachable unreachable) {
            System.err.println("gesher app-links: " + host + " unreachable: " + unreachable.getMessage());
            return DomainVerifications.STATE_UNREACHABLE;
        } catch (IOException invalid) {
            System.err.println("gesher app-links: " + host + ": " + invalid.getMessage());
            return DomainVerifications.STATE_INVALID_RESPONSE;
        }
        Boolean granted = grants(statements, packageName, signers);
        if (granted == null) return DomainVerifications.STATE_INVALID_RESPONSE;
        return granted ? DomainVerifications.STATE_SUCCESS : DomainVerifications.STATE_NOT_GRANTED;
    }

    /**
     * Whether the statement list grants {@link #RELATION} to the package and all of
     * {@code signers}; null when it is not a statement list. {@code include} statements
     * are not followed (docs/app-links.md).
     */
    static Boolean grants(String statements, String packageName, List<String> signers) {
        List<Object> list;
        try {
            list = PasskeyJson.asArray(PasskeyJson.parse(statements));
        } catch (IllegalArgumentException malformed) {
            return null;
        }
        if (list == null) return null;
        Set<String> granted = new HashSet<>();
        for (Object element : list) {
            Map<String, Object> statement = PasskeyJson.asObject(element);
            if (statement == null) continue;
            List<Object> relations = PasskeyJson.asArray(statement.get("relation"));
            Map<String, Object> target = PasskeyJson.asObject(statement.get("target"));
            if (relations == null || target == null || !relations.contains(RELATION)) continue;
            if (!"android_app".equals(target.get("namespace"))
                    || !packageName.equals(target.get("package_name"))) {
                continue;
            }
            List<Object> fingerprints = PasskeyJson.asArray(target.get("sha256_cert_fingerprints"));
            if (fingerprints == null) continue;
            for (Object value : fingerprints) {
                if (value instanceof String) granted.add(((String) value).toUpperCase(Locale.ROOT));
            }
        }
        for (String signer : signers) {
            if (!granted.contains(signer.toUpperCase(Locale.ROOT))) return false;
        }
        return true;
    }

    private static boolean transientStatus(int status) {
        return status == 408 || status == 429 || status >= 500;
    }

    private static long remaining(long deadline) {
        return Math.max(0, TimeUnit.NANOSECONDS.toMillis(deadline - System.nanoTime()));
    }

    private InetAddress[] resolve(String host, long deadline) throws IOException {
        Future<InetAddress[]> lookup = resolvers().submit(() -> mResolver.resolve(host));
        try {
            InetAddress[] addresses = lookup.get(remaining(deadline), TimeUnit.MILLISECONDS);
            if (addresses == null || addresses.length == 0) throw new Unreachable("no address", null);
            return addresses;
        } catch (TimeoutException late) {
            lookup.cancel(true);
            throw new Unreachable("name resolution deadline", late);
        } catch (ExecutionException failure) {
            throw new Unreachable("name resolution: " + failure.getCause(), failure.getCause());
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            throw new Unreachable("interrupted", interrupted);
        }
    }

    /**
     * The endpoints (address and port) of the HTTP proxies the platform selects for
     * {@code uri}; a proxy named by host is resolved within the request's deadline.
     */
    private Set<InetSocketAddress> proxies(URI uri, long deadline) {
        Set<InetSocketAddress> result = new HashSet<>();
        try {
            ProxySelector selector = ProxySelector.getDefault();
            if (selector == null) return result;
            for (Proxy proxy : selector.select(uri)) {
                if (proxy.type() == Proxy.Type.DIRECT || !(proxy.address() instanceof InetSocketAddress)) continue;
                InetSocketAddress address = (InetSocketAddress) proxy.address();
                if (address.getAddress() != null) {
                    result.add(new InetSocketAddress(address.getAddress(), address.getPort()));
                } else {
                    String name = address.getHostString();
                    Future<InetAddress[]> lookup = resolvers().submit(() -> InetAddress.getAllByName(name));
                    try {
                        for (InetAddress resolved : lookup.get(remaining(deadline), TimeUnit.MILLISECONDS)) {
                            result.add(new InetSocketAddress(resolved, address.getPort()));
                        }
                    } catch (TimeoutException | ExecutionException unresolved) {
                        lookup.cancel(true);
                    }
                }
            }
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        } catch (RuntimeException unknown) {
            // Without a known proxy, only a public direct address is accepted.
        }
        return result;
    }

    /**
     * Checks the address each TLS connection actually reaches before the handshake: a
     * public address, or the platform's configured proxy (which resolves the name itself).
     * This also defeats a name that resolves differently at connection time.
     */
    private static final class Guard extends SSLSocketFactory {
        private final SSLSocketFactory mDelegate;
        private final AddressPolicy mPolicy;
        private final Set<InetSocketAddress> mProxies;

        Guard(SSLSocketFactory delegate, AddressPolicy policy, Set<InetSocketAddress> proxies) {
            mDelegate = delegate;
            mPolicy = policy;
            mProxies = proxies;
        }

        // A non-public peer is accepted only as a configured proxy, at its own port.
        private boolean allowed(Socket socket) {
            InetAddress address = socket.getInetAddress();
            return address != null && (mPolicy.allowed(address)
                    || mProxies.contains(new InetSocketAddress(address, socket.getPort())));
        }

        private Socket check(Socket socket) throws IOException {
            InetAddress address = socket.getInetAddress();
            if (!allowed(socket)) {
                socket.close();
                throw new NonPublic("connected to " + address);
            }
            return socket;
        }

        @Override public String[] getDefaultCipherSuites() { return mDelegate.getDefaultCipherSuites(); }
        @Override public String[] getSupportedCipherSuites() { return mDelegate.getSupportedCipherSuites(); }

        @Override public Socket createSocket() throws IOException {
            // An unconnected TLS socket would connect where it cannot be checked; HTTP
            // clients then connect a plain socket and layer TLS over it, which is checked.
            // (SocketFactory's own "not implemented" form, which HTTP clients recognize.)
            SocketException unsupported = new SocketException("Unconnected sockets not implemented");
            unsupported.initCause(new UnsupportedOperationException());
            throw unsupported;
        }

        @Override public Socket createSocket(Socket socket, String host, int port, boolean autoClose)
                throws IOException {
            InetAddress address = socket.getInetAddress();
            if (!allowed(socket)) {
                if (autoClose) socket.close();
                throw new NonPublic("connected to " + address);
            }
            return mDelegate.createSocket(socket, host, port, autoClose);
        }

        @Override public Socket createSocket(String host, int port) throws IOException {
            return check(mDelegate.createSocket(host, port));
        }

        @Override public Socket createSocket(String host, int port, InetAddress local, int localPort)
                throws IOException {
            return check(mDelegate.createSocket(host, port, local, localPort));
        }

        @Override public Socket createSocket(InetAddress host, int port) throws IOException {
            return check(mDelegate.createSocket(host, port));
        }

        @Override public Socket createSocket(InetAddress address, int port, InetAddress local, int localPort)
                throws IOException {
            return check(mDelegate.createSocket(address, port, local, localPort));
        }
    }

    private static NonPublic nonPublic(Throwable failure) {
        for (Throwable cause = failure; cause != null; cause = cause.getCause()) {
            if (cause instanceof NonPublic) return (NonPublic) cause;
        }
        return null;
    }

    /** The body of the host's statement list; Unreachable for failures worth retrying. */
    String fetch(String host) throws IOException {
        if (!validHost(host)) throw new IOException("not a host name");
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(mTotalMs);
        URI uri = URI.create("https://" + host + "/.well-known/assetlinks.json");
        // Refuse a name that only has non-public addresses before connecting at all, with
        // or without a proxy: through a proxy only the proxy's own resolution decides the
        // address reached, so a name that resolves here only to the user's network is
        // never sent to it (docs/app-links.md).
        boolean anyAllowed = false;
        for (InetAddress address : resolve(host, deadline)) anyAllowed |= mPolicy.allowed(address);
        Set<InetSocketAddress> proxies = proxies(uri, deadline);
        if (!anyAllowed) throw new NonPublic(host + " has no public address");
        // The host is a validated name, so the URL can only be this host's well-known file.
        HttpURLConnection connection;
        try {
            connection = mConnector.open(uri.toURL());
        } catch (IOException failure) {
            throw new Unreachable("open: " + failure, failure);
        }
        AtomicBoolean expired = new AtomicBoolean();
        ScheduledFuture<?> watchdog = watchdog().schedule(() -> {
            expired.set(true);
            connection.disconnect();
        }, remaining(deadline), TimeUnit.MILLISECONDS);
        try {
            if (!(connection instanceof HttpsURLConnection)) throw new IOException("not an HTTPS connection");
            HttpsURLConnection https = (HttpsURLConnection) connection;
            https.setSSLSocketFactory(new Guard(https.getSSLSocketFactory(), mPolicy, proxies));
            connection.setInstanceFollowRedirects(false);
            connection.setConnectTimeout(mConnectMs);
            connection.setReadTimeout(mReadMs);
            connection.setUseCaches(false);
            connection.setRequestMethod("GET");
            connection.setRequestProperty("Accept", "application/json");
            int status;
            try {
                status = connection.getResponseCode();
            } catch (IOException failure) {
                NonPublic refused = nonPublic(failure);
                if (refused != null) throw refused;
                throw new Unreachable(expired.get() ? "deadline" : "request: " + failure, failure);
            }
            if (status != HttpURLConnection.HTTP_OK) {
                if (transientStatus(status)) throw new Unreachable("HTTP " + status, null);
                // Includes every redirect: asset links must be served directly.
                throw new IOException("HTTP " + status);
            }
            String type = connection.getContentType();
            if (type == null || !type.toLowerCase(Locale.ROOT).startsWith("application/json")) {
                throw new IOException("content type " + type);
            }
            if (connection.getContentLengthLong() > MAX_BYTES) throw new TooLarge();
            ByteArrayOutputStream body = new ByteArrayOutputStream();
            try (InputStream in = connection.getInputStream()) {
                byte[] buffer = new byte[8192];
                int count;
                while ((count = in.read(buffer)) > 0) {
                    if (body.size() + count > MAX_BYTES) throw new TooLarge();
                    body.write(buffer, 0, count);
                    if (expired.get()) throw new Unreachable("deadline", null);
                }
            } catch (Unreachable | TooLarge failure) {
                throw failure;
            } catch (IOException failure) {
                throw new Unreachable(expired.get() ? "deadline" : "read: " + failure, failure);
            }
            if (expired.get()) throw new Unreachable("deadline", null);
            // No byte order mark: RFC 8259 forbids sending one and Android's verifier is
            // not documented to accept one (docs/app-links.md).
            try {
                return StandardCharsets.UTF_8.newDecoder()
                        .onMalformedInput(CodingErrorAction.REPORT)
                        .onUnmappableCharacter(CodingErrorAction.REPORT)
                        .decode(java.nio.ByteBuffer.wrap(body.toByteArray())).toString();
            } catch (CharacterCodingException malformed) {
                throw new IOException("not UTF-8");
            }
        } catch (IOException failure) {
            if (failure instanceof NonPublic || failure instanceof Unreachable || failure instanceof TooLarge) {
                throw failure;
            }
            if (expired.get()) throw new Unreachable("deadline", failure);
            throw failure;
        } finally {
            watchdog.cancel(false);
            connection.disconnect();
        }
    }
}
