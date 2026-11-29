/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.net.nsd;

import android.content.Context;
import android.net.Network;
import android.net.ConnectivityManager;
import android.net.NetworkRequest;
import android.os.Handler;
import android.os.HandlerThread;
import com.gesher.net.MdnsMessage;
import com.gesher.net.WindowsNsd;
import com.gesher.net.WindowsNsdRegistration;
import com.gesher.net.WindowsNsdResolver;

import java.io.IOException;
import java.util.IdentityHashMap;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.Executor;
import java.util.concurrent.RejectedExecutionException;

/**
 * Android 16 NSD API on real Windows DNS-SD: browsing through DnsStartMulticastQuery,
 * resolution and service-info subscriptions from real mDNS responses with byte-exact
 * TXT (WindowsNsdResolver), and registration through Windows' own responder
 * (WindowsNsdRegistration). See docs/research/nsd-windows-browse-2026-11-18.md and
 * docs/research/nsd-windows-resolve-register-2026-11-28.md.
 */
public final class NsdManager {
    public static final String ACTION_NSD_STATE_CHANGED = "android.net.nsd.STATE_CHANGED";
    public static final String EXTRA_NSD_STATE = "nsd_state";
    public static final int NSD_STATE_DISABLED = 1;
    public static final int NSD_STATE_ENABLED = 2;

    public static final int PROTOCOL_DNS_SD = 0x0001;

    public static final int FAILURE_INTERNAL_ERROR = 0;
    public static final int FAILURE_ALREADY_ACTIVE = 3;
    public static final int FAILURE_MAX_LIMIT = 4;
    public static final int FAILURE_OPERATION_NOT_RUNNING = 5;
    public static final int FAILURE_BAD_PARAMETERS = 6;

    public interface DiscoveryListener {
        void onStartDiscoveryFailed(String serviceType, int errorCode);

        void onStopDiscoveryFailed(String serviceType, int errorCode);

        void onDiscoveryStarted(String serviceType);

        void onDiscoveryStopped(String serviceType);

        void onServiceFound(NsdServiceInfo serviceInfo);

        void onServiceLost(NsdServiceInfo serviceInfo);
    }

    public interface RegistrationListener {
        void onRegistrationFailed(NsdServiceInfo serviceInfo, int errorCode);

        void onUnregistrationFailed(NsdServiceInfo serviceInfo, int errorCode);

        void onServiceRegistered(NsdServiceInfo serviceInfo);

        void onServiceUnregistered(NsdServiceInfo serviceInfo);
    }

    public interface ResolveListener {
        void onResolveFailed(NsdServiceInfo serviceInfo, int errorCode);

        void onServiceResolved(NsdServiceInfo serviceInfo);

        default void onResolutionStopped(NsdServiceInfo serviceInfo) {
        }

        default void onStopResolutionFailed(NsdServiceInfo serviceInfo, int errorCode) {
        }
    }

    public interface ServiceInfoCallback {
        void onServiceInfoCallbackRegistrationFailed(int errorCode);

        void onServiceUpdated(NsdServiceInfo serviceInfo);

        void onServiceLost();

        void onServiceInfoCallbackUnregistered();
    }

    private final Executor mMainExecutor = Runnable::run;
    private final Executor mServiceExecutor;
    private final WindowsNsd.Factory mBackend;
    private final WindowsNsdResolver.Factory mResolver;
    private final WindowsNsdRegistration.Factory mRegistrar;
    private final Context mContext;
    // mDiscoveries is also the lock for mOperations: listener identity is shared
    // across discovery, resolution, registration and service-info callbacks.
    private final Map<DiscoveryListener, Discovery> mDiscoveries = new IdentityHashMap<>();
    private final Map<Object, Operation> mOperations = new IdentityHashMap<>();
    private static final int MAX_REQUESTS = 200;

    /** A resolution, registration or service-info subscription owned by one listener. */
    private static final class Operation {
        final Executor executor;
        final NsdServiceInfo original;
        WindowsNsdResolver.Session resolution;
        WindowsNsdRegistration.Session registration;
        boolean stopPending;
        Operation(Executor executor, NsdServiceInfo original) {
            this.executor = executor;
            this.original = original;
        }
        void stop() {
            stopPending = true;
            if (resolution != null) resolution.stop();
            if (registration != null) registration.unregister();
        }
    }

    private static final class CallbackThread {
        static final Executor EXECUTOR;
        static {
            HandlerThread thread = new HandlerThread("Gesher-NsdManager");
            thread.setDaemon(true);
            thread.start();
            Handler handler = new Handler(thread.getLooper());
            EXECUTOR = command -> {
                if (!handler.post(command)) throw new RejectedExecutionException("NSD callback thread stopped");
            };
        }
    }
    private static final class Discovery {
        final String serviceType;
        final Executor executor;
        WindowsNsd.Session session;
        boolean stopPending;
        ConnectivityManager connectivity;
        ConnectivityManager.NetworkCallback networks;
        boolean networksRegistered;
        long networkGeneration;
        final Map<Integer, Long> selected = new java.util.HashMap<>();
        Discovery(String serviceType, Executor executor) {
            this.serviceType = serviceType;
            this.executor = executor;
        }
    }

    public NsdManager(Context context) {
        if (context != null) {
            context.enforcePermission("android.permission.INTERNET",
                    android.os.Process.myPid(), android.os.Process.myUid(), "NsdService");
            Context app = context.getApplicationContext();
            mContext = app != null ? app : context;
        } else mContext = null;
        WindowsNsd.enforceInternetPermission();
        mServiceExecutor = CallbackThread.EXECUTOR;
        mBackend = WindowsNsd.factory();
        mResolver = WindowsNsdResolver.factory();
        mRegistrar = WindowsNsdRegistration.factory();
    }

    // Explicit fixture injection; ordinary construction always selects WindowsNsd.
    // Fixtures that supply only a browse backend get backends that fail explicitly
    // instead of reaching the network.
    private NsdManager(Executor serviceExecutor, WindowsNsd.Factory backend) {
        this(null, serviceExecutor, backend);
    }

    private NsdManager(Context context, Executor serviceExecutor, WindowsNsd.Factory backend) {
        this(context, serviceExecutor, backend, (name, type, scope, once, callback) -> {
            callback.failed(FAILURE_INTERNAL_ERROR);
            return () -> {};
        }, (request, callback) -> {
            callback.failed(FAILURE_INTERNAL_ERROR);
            return () -> {};
        });
    }

    private NsdManager(Context context, Executor serviceExecutor, WindowsNsd.Factory backend,
            WindowsNsdResolver.Factory resolver, WindowsNsdRegistration.Factory registrar) {
        mContext = context;
        mServiceExecutor = Objects.requireNonNull(serviceExecutor);
        mBackend = Objects.requireNonNull(backend);
        mResolver = Objects.requireNonNull(resolver);
        mRegistrar = Objects.requireNonNull(registrar);
    }

    // Callers hold mDiscoveries.
    private boolean inUseLocked(Object listener) {
        return mDiscoveries.containsKey(listener) || mOperations.containsKey(listener);
    }

    private int activeLocked() {
        return mDiscoveries.size() + mOperations.size();
    }

    /**
     * Submits an application callback through the service dispatcher. A terminal
     * event removes the listener first, so nothing reaches it afterwards and the
     * listener can be reused from the callback itself.
     */
    private void dispatch(Object listener, Operation operation, boolean terminal, Runnable callback) {
        mServiceExecutor.execute(() -> {
            synchronized (mDiscoveries) {
                if (mOperations.get(listener) != operation) return;
                if (terminal) mOperations.remove(listener);
            }
            try {
                operation.executor.execute(callback);
            } catch (RejectedExecutionException error) {
                synchronized (mDiscoveries) {
                    if (mOperations.get(listener) == operation) mOperations.remove(listener);
                    operation.stop();
                }
                throw error;
            }
        });
    }

    /** Reserves the listener; returns false when the request limit is reached. */
    private boolean admit(Object listener, Operation operation) {
        synchronized (mDiscoveries) {
            if (inUseLocked(listener)) throw new IllegalArgumentException("listener already in use");
            boolean admitted = activeLocked() < MAX_REQUESTS;
            mOperations.put(listener, operation);
            return admitted;
        }
    }

    private WindowsNsd.Scope scope(Network network) {
        if (network == null) return mBackend::interfaces;
        int index = network.netId - 100;
        return () -> {
            if (network.netId <= 100 || index <= 0) throw new IOException("Invalid network");
            for (int present : mBackend.interfaces()) if (present == index) return new int[] {index};
            // Never send a network-bound request over a different adapter.
            return new int[0];
        };
    }

    // --- registering ---------------------------------------------------------------

    public void registerService(NsdServiceInfo serviceInfo, int protocolType,
            RegistrationListener listener) {
        registerService(serviceInfo, protocolType, mMainExecutor, listener);
    }

    public void registerService(NsdServiceInfo serviceInfo, int protocolType,
            Executor executor, RegistrationListener listener) {
        register(serviceInfo, protocolType, 0, null, executor, listener);
    }

    public void registerService(AdvertisingRequest advertisingRequest, Executor executor,
            RegistrationListener listener) {
        Objects.requireNonNull(advertisingRequest, "AdvertisingRequest cannot be null");
        register(advertisingRequest.getServiceInfo(), advertisingRequest.getProtocolType(),
                advertisingRequest.getFlags(), advertisingRequest.getTtl(), executor, listener);
    }

    private void register(NsdServiceInfo serviceInfo, int protocolType, long flags,
            java.time.Duration ttl, Executor executor, RegistrationListener listener) {
        checkServiceInfoForRegistration(serviceInfo);
        checkProtocol(protocolType);
        Objects.requireNonNull(executor, "executor cannot be null");
        Objects.requireNonNull(listener, "listener cannot be null");
        NsdServiceInfo original = new NsdServiceInfo(serviceInfo);
        if ((flags & AdvertisingRequest.NSD_ADVERTISING_UPDATE_ONLY) != 0) {
            // Updates change advertised subtypes, which Windows' responder cannot
            // publish. As AOSP on REGISTER_SERVICE_FAILED, the failure is terminal and
            // retires the listener; the advertisement it can no longer reach is withdrawn.
            Operation existing;
            synchronized (mDiscoveries) { existing = mOperations.get(listener); }
            if (existing == null || existing.registration == null) {
                throw new IllegalArgumentException("listener not registered");
            }
            dispatch(listener, existing, true, () -> listener.onRegistrationFailed(original, FAILURE_INTERNAL_ERROR));
            synchronized (mDiscoveries) { existing.stop(); }
            return;
        }
        Operation operation = new Operation(executor, original);
        if (!admit(listener, operation)) {
            dispatch(listener, operation, true, () -> listener.onRegistrationFailed(original, FAILURE_MAX_LIMIT));
            return;
        }
        WindowsNsdRegistration.Request request = registrationRequest(original, flags, ttl);
        if (request == null) {
            // Windows cannot advertise exactly what was asked; never advertise other data.
            dispatch(listener, operation, true, () ->
                    listener.onRegistrationFailed(original, FAILURE_INTERNAL_ERROR));
            return;
        }
        try {
            WindowsNsdRegistration.Session session = mRegistrar.start(request,
                    new WindowsNsdRegistration.Callback() {
                        public void registered(String name) {
                            // As AOSP r4 NsdService.onRegisterServiceSucceeded: the selected
                            // name, a null type, and the request's hostname (always null here:
                            // custom hostnames are not publishable through Windows).
                            NsdServiceInfo result = new NsdServiceInfo(name, null);
                            dispatch(listener, operation, false, () -> listener.onServiceRegistered(result));
                        }
                        public void failed(int error) {
                            dispatch(listener, operation, true, () -> listener.onRegistrationFailed(original, error));
                        }
                        public void unregistered() {
                            dispatch(listener, operation, true, () -> listener.onServiceUnregistered(original));
                        }
                        public void unregisterFailed(int error) {
                            dispatch(listener, operation, true,
                                    () -> listener.onUnregistrationFailed(original, error));
                        }
                    });
            synchronized (mDiscoveries) {
                operation.registration = session;
                if (operation.stopPending) session.unregister();
            }
        } catch (RuntimeException | Error error) {
            synchronized (mDiscoveries) {
                if (mOperations.get(listener) == operation) mOperations.remove(listener);
            }
            throw error;
        }
    }

    /** The Windows registration for this request, or null when Windows cannot publish it exactly. */
    private WindowsNsdRegistration.Request registrationRequest(NsdServiceInfo info, long flags,
            java.time.Duration ttl) {
        String type = WindowsNsd.baseType(info.getServiceType());
        if (type == null || info.getServiceName() == null) return null;
        if ((flags & AdvertisingRequest.FLAG_OFFLOAD_ONLY) != 0 || ttl != null) return null;
        if (!info.getSubtypes().isEmpty() || info.getHostname() != null
                || !info.getHostAddresses().isEmpty() || info.getPublicKey() != null) {
            return null;
        }
        if (type.indexOf(',') >= 0 || !info.getServiceType().matches("^_[^.,]+\\._(?:tcp|udp)\\.?$")) {
            return null;  // legacy subtype syntax in the type: subtypes are not publishable
        }
        String name = WindowsNsdRegistration.truncateName(info.getServiceName());
        // Windows splits the instance name at every dot, even an escaped one.
        if (name.isEmpty() || name.indexOf('.') >= 0 || name.indexOf('\\') >= 0) return null;
        // Windows advertises a label containing non-ASCII characters in lower case;
        // only a name it advertises unchanged can be reported as registered.
        boolean ascii = name.chars().allMatch(ch -> ch < 0x80);
        if (!ascii && !name.equals(name.toLowerCase(java.util.Locale.ROOT))) return null;
        String[][] properties = WindowsNsdRegistration.properties(info.getAttributes());
        if (properties == null) return null;
        int index = 0;
        Network network = info.getNetwork();
        if (network != null) {
            index = network.netId - 100;
            boolean present = false;
            try {
                for (int i : mBackend.interfaces()) present |= i == index;
            } catch (IOException | RuntimeException error) {
                return null;
            }
            if (index <= 0 || !present) return null;
        }
        return new WindowsNsdRegistration.Request(name, type, info.getPort(), properties[0],
                properties[1], index);
    }

    public void unregisterService(RegistrationListener listener) {
        Objects.requireNonNull(listener, "listener cannot be null");
        synchronized (mDiscoveries) {
            Operation operation = mOperations.get(listener);
            if (operation == null) throw new IllegalArgumentException("listener not registered");
            if (operation.stopPending) return;
            operation.stop();
        }
    }

    // --- discovering ---------------------------------------------------------------

    public void discoverServices(String serviceType, int protocolType,
            DiscoveryListener listener) {
        discoverServices(serviceType, protocolType, (Network) null, mMainExecutor, listener);
    }

    public void discoverServices(String serviceType, int protocolType, Network network,
            Executor executor, DiscoveryListener listener) {
        startDiscovery(serviceType, null, protocolType, network, null, executor, listener);
    }

    public void discoverServices(DiscoveryRequest request, Executor executor,
            DiscoveryListener listener) {
        Objects.requireNonNull(request, "DiscoveryRequest cannot be null");
        startDiscovery(request.getServiceType(), request.getSubtype(), request.getProtocolType(),
                request.getNetwork(), null, executor, listener);
    }

    public void discoverServices(String serviceType, int protocolType, NetworkRequest request,
            Executor executor, DiscoveryListener listener) {
        Objects.requireNonNull(request, "NetworkRequest cannot be null");
        startDiscovery(serviceType, null, protocolType, null, request, executor, listener);
    }

    private void dispatch(DiscoveryListener listener, Discovery discovery, boolean terminal,
            Runnable callback) {
        mServiceExecutor.execute(() -> {
            synchronized (mDiscoveries) {
                if (mDiscoveries.get(listener) != discovery) return;
                if (terminal) mDiscoveries.remove(listener);
            }
            if (terminal) detachNetworks(discovery);
            try {
                // AOSP submits callbacks in handler order. An application-supplied
                // executor still controls their execution order and concurrency.
                discovery.executor.execute(callback);
            } catch (RejectedExecutionException error) {
                synchronized (mDiscoveries) {
                    if (mDiscoveries.get(listener) == discovery) mDiscoveries.remove(listener);
                    discovery.stopPending = true;
                    if (discovery.session != null) discovery.session.stop();
                }
                if (!terminal) detachNetworks(discovery);
                throw error;
            }
        });
    }

    private static void detachNetworks(Discovery discovery) {
        ConnectivityManager connectivity;
        ConnectivityManager.NetworkCallback networks;
        synchronized (discovery) {
            connectivity = discovery.connectivity;
            networks = discovery.networksRegistered ? discovery.networks : null;
            discovery.networksRegistered = false;
            discovery.networks = null;
            discovery.connectivity = null;
        }
        if (networks != null) connectivity.unregisterNetworkCallback(networks);
    }

    private void startDiscovery(String serviceType, String subtype, int protocolType,
            Network network, NetworkRequest request, Executor executor, DiscoveryListener listener) {
        if (serviceType == null || serviceType.isEmpty()) {
            throw new IllegalArgumentException("Service type cannot be empty");
        }
        checkProtocol(protocolType);
        Objects.requireNonNull(executor, "executor cannot be null");
        Objects.requireNonNull(listener, "listener cannot be null");
        synchronized (mDiscoveries) {
            // API36 rejects an already-used listener before the NetworkRequest
            // tracker reaches ConnectivityManager's permission check. Do not
            // reserve a new listener if that permission check then fails.
            if (inUseLocked(listener)) throw new IllegalArgumentException("listener already in use");
        }
        if (request != null && mContext != null) {
            mContext.enforcePermission("android.permission.ACCESS_NETWORK_STATE",
                    android.os.Process.myPid(), android.os.Process.myUid(), "NsdService");
        }
        Discovery discovery = new Discovery(serviceType, executor);
        boolean overLimit;
        synchronized (mDiscoveries) {
            // Another thread may have registered it during permission checking.
            if (inUseLocked(listener)) throw new IllegalArgumentException("listener already in use");
            overLimit = activeLocked() >= MAX_REQUESTS;
            mDiscoveries.put(listener, discovery);
        }
        if (overLimit) {
            dispatch(listener, discovery, true, () ->
                    listener.onStartDiscoveryFailed(serviceType, FAILURE_MAX_LIMIT));
            return;
        }
        try {
            WindowsNsd.Scope scope;
            if (request != null) {
                if (mContext == null) {
                    dispatch(listener, discovery, true, () -> listener.onStartDiscoveryFailed(
                            serviceType, FAILURE_INTERNAL_ERROR));
                    return;
                }
                discovery.connectivity = mContext.getSystemService(ConnectivityManager.class);
                discovery.networks = new ConnectivityManager.NetworkCallback() {
                    @Override public void onAvailable(Network value) {
                        synchronized (discovery.selected) {
                            int index = value.netId - 100;
                            if (!discovery.selected.containsKey(index)) {
                                discovery.selected.put(index, ++discovery.networkGeneration);
                            }
                        }
                    }
                    @Override public void onLost(Network value) {
                        synchronized (discovery.selected) { discovery.selected.remove(value.netId - 100); }
                    }
                };
                discovery.connectivity.registerNetworkCallback(request, discovery.networks);
                discovery.networksRegistered = true;
                scope = new WindowsNsd.Scope() {
                    @Override public int[] interfaces() {
                        synchronized (discovery.selected) {
                            int[] indices = new int[discovery.selected.size()];
                            int i = 0;
                            for (int index : discovery.selected.keySet()) indices[i++] = index;
                            return indices;
                        }
                    }
                    @Override public Map<Integer, Long> snapshot() {
                        synchronized (discovery.selected) {
                            return new java.util.HashMap<>(discovery.selected);
                        }
                    }
                };
            } else scope = scope(network);

            WindowsNsd.Session session = mBackend.start(serviceType, subtype, scope,
                    new WindowsNsd.Callback() {
                        public void started() {
                            dispatch(listener, discovery, false, () -> listener.onDiscoveryStarted(serviceType));
                        }
                        private NsdServiceInfo info(String name, String type, int index, long expiry, String subtype) {
                            NsdServiceInfo info = new NsdServiceInfo();
                            info.setServiceName(name);
                            info.setServiceType(type);
                            info.setNetwork(new Network(index + 100));
                            if (expiry >= 0) info.setExpirationTime(java.time.Instant.ofEpochMilli(expiry));
                            if (subtype != null) info.setSubtypes(java.util.Set.of(subtype));
                            return info;
                        }
                        public void found(String name, String type, int index) { found(name, type, index, -1, null); }
                        public void found(String name, String type, int index, long expiry, String subtype) {
                            NsdServiceInfo value = info(name, type, index, expiry, subtype);
                            dispatch(listener, discovery, false, () -> listener.onServiceFound(value));
                        }
                        public void lost(String name, String type, int index) { lost(name, type, index, -1, null); }
                        public void lost(String name, String type, int index, long expiry, String subtype) {
                            NsdServiceInfo value = info(name, type, index, expiry, subtype);
                            dispatch(listener, discovery, false, () -> listener.onServiceLost(value));
                        }
                        public void stopped() {
                            dispatch(listener, discovery, true, () -> listener.onDiscoveryStopped(serviceType));
                        }
                        public void stopFailed(int error) {
                            dispatch(listener, discovery, true, () -> listener.onStopDiscoveryFailed(serviceType, error));
                        }
                        public void failed(int error) {
                            dispatch(listener, discovery, true, () -> listener.onStartDiscoveryFailed(serviceType, error));
                        }
                    });
            synchronized (mDiscoveries) {
                discovery.session = session;
                if (discovery.stopPending) session.stop();
            }
        } catch (RuntimeException | Error error) {
            synchronized (mDiscoveries) {
                if (mDiscoveries.get(listener) == discovery) mDiscoveries.remove(listener);
                if (discovery.session != null) discovery.session.stop();
            }
            try { detachNetworks(discovery); }
            catch (RuntimeException | Error cleanup) { error.addSuppressed(cleanup); }
            throw error;
        }
    }

    public void stopServiceDiscovery(DiscoveryListener listener) {
        Objects.requireNonNull(listener, "listener cannot be null");
        synchronized (mDiscoveries) {
            Discovery discovery = mDiscoveries.get(listener);
            if (discovery == null) throw new IllegalArgumentException("listener not registered");
            // Registration remains live until the terminal event is dispatched.
            if (discovery.stopPending) return;
            discovery.stopPending = true;
            if (discovery.session != null) discovery.session.stop();
        }
    }

    // --- resolving -----------------------------------------------------------------

    @Deprecated
    public void resolveService(NsdServiceInfo serviceInfo, ResolveListener listener) {
        resolveService(serviceInfo, mMainExecutor, listener);
    }

    public void resolveService(NsdServiceInfo serviceInfo, Executor executor,
            ResolveListener listener) {
        checkServiceInfo(serviceInfo);
        Objects.requireNonNull(executor, "executor cannot be null");
        Objects.requireNonNull(listener, "listener cannot be null");
        NsdServiceInfo original = new NsdServiceInfo(serviceInfo);
        Operation operation = new Operation(executor, original);
        if (!admit(listener, operation)) {
            dispatch(listener, operation, true, () -> listener.onResolveFailed(original, FAILURE_MAX_LIMIT));
            return;
        }
        String type = WindowsNsd.baseType(original.getServiceType());
        if (type == null) {
            dispatch(listener, operation, true, () -> listener.onResolveFailed(original, FAILURE_INTERNAL_ERROR));
            return;
        }
        startResolver(listener, operation, type, true, new WindowsNsdResolver.Callback() {
            public void updated(WindowsNsdResolver.Result result) {
                // Resolved service types keep Android's historical leading dot.
                NsdServiceInfo value = resolved(result, "." + type);
                dispatch(listener, operation, true, () -> listener.onServiceResolved(value));
            }
            public void lost() {}
            public void failed(int error) {
                dispatch(listener, operation, true, () -> listener.onResolveFailed(original, error));
            }
            public void stopped() {
                dispatch(listener, operation, true, () -> listener.onResolutionStopped(original));
            }
        });
    }

    private void startResolver(Object listener, Operation operation, String type, boolean once,
            WindowsNsdResolver.Callback callback) {
        try {
            WindowsNsdResolver.Session session = mResolver.start(operation.original.getServiceName(), type,
                    scope(operation.original.getNetwork()), once, callback);
            synchronized (mDiscoveries) {
                operation.resolution = session;
                if (operation.stopPending) session.stop();
            }
        } catch (RuntimeException | Error error) {
            synchronized (mDiscoveries) {
                if (mOperations.get(listener) == operation) mOperations.remove(listener);
            }
            throw error;
        }
    }

    /** Builds the Android value of a resolved service, as NsdService does from an mDNS response. */
    private static NsdServiceInfo resolved(WindowsNsdResolver.Result result, String type) {
        NsdServiceInfo info = new NsdServiceInfo(result.name, type);
        info.setPort(result.port);
        info.setHostname(result.hostname);
        // TXT strings: "key" (null value) or "key=bytes", bytes kept exactly. As AOSP's
        // MdnsServiceInfo (RFC 6763 section 6.4): keys are lower-cased and only the first
        // occurrence of a key counts, a bare one included.
        java.util.LinkedHashMap<String, byte[]> attributes = new java.util.LinkedHashMap<>();
        for (byte[] entry : MdnsMessage.txtStrings(result.txt)) {
            int split = -1;
            for (int i = 0; i < entry.length; i++) if (entry[i] == '=') { split = i; break; }
            String key = new String(entry, 0, split < 0 ? entry.length : split,
                    java.nio.charset.StandardCharsets.UTF_8).toLowerCase(java.util.Locale.ENGLISH);
            if (key.isEmpty() || attributes.containsKey(key)) continue;
            byte[] value = split < 0 ? null : java.util.Arrays.copyOfRange(entry, split + 1, entry.length);
            attributes.put(key, value);
        }
        for (Map.Entry<String, byte[]> attribute : attributes.entrySet()) {
            try {
                info.setAttribute(attribute.getKey(), attribute.getValue());
            } catch (IllegalArgumentException invalid) {
                // NsdService skips an attribute NsdServiceInfo rejects.
            }
        }
        info.setHostAddresses(result.addresses);
        info.setNetwork(new Network(result.ifIndex + 100));
        info.setExpirationTime(java.time.Instant.ofEpochSecond(result.expirationMillis / 1000));
        return info;
    }

    public void stopServiceResolution(ResolveListener listener) {
        Objects.requireNonNull(listener, "listener cannot be null");
        stopOperation(listener);
    }

    private void stopOperation(Object listener) {
        synchronized (mDiscoveries) {
            Operation operation = mOperations.get(listener);
            if (operation == null || operation.registration != null) {
                throw new IllegalArgumentException("listener not registered");
            }
            if (operation.stopPending) return;
            operation.stop();
        }
    }

    public void registerServiceInfoCallback(NsdServiceInfo serviceInfo, Executor executor,
            ServiceInfoCallback listener) {
        checkServiceInfo(serviceInfo);
        Objects.requireNonNull(executor, "executor cannot be null");
        Objects.requireNonNull(listener, "listener cannot be null");
        NsdServiceInfo original = new NsdServiceInfo(serviceInfo);
        Operation operation = new Operation(executor, original);
        if (!admit(listener, operation)) {
            dispatch(listener, operation, true,
                    () -> listener.onServiceInfoCallbackRegistrationFailed(FAILURE_MAX_LIMIT));
            return;
        }
        String type = WindowsNsd.baseType(original.getServiceType());
        if (type == null) {
            dispatch(listener, operation, true,
                    () -> listener.onServiceInfoCallbackRegistrationFailed(FAILURE_BAD_PARAMETERS));
            return;
        }
        startResolver(listener, operation, type, false, new WindowsNsdResolver.Callback() {
            public void updated(WindowsNsdResolver.Result result) {
                NsdServiceInfo value = resolved(result, type);
                dispatch(listener, operation, false, () -> listener.onServiceUpdated(value));
            }
            public void lost() {
                dispatch(listener, operation, false, listener::onServiceLost);
            }
            public void failed(int error) {
                dispatch(listener, operation, true, () -> listener.onServiceInfoCallbackRegistrationFailed(error));
            }
            public void stopped() {
                dispatch(listener, operation, true, listener::onServiceInfoCallbackUnregistered);
            }
        });
    }

    public void unregisterServiceInfoCallback(ServiceInfoCallback listener) {
        Objects.requireNonNull(listener, "listener cannot be null");
        stopOperation(listener);
    }

    // --- checks ----------------------------------------------------------------------

    private static void checkServiceInfo(NsdServiceInfo serviceInfo) {
        Objects.requireNonNull(serviceInfo, "NsdServiceInfo cannot be null");
        if (serviceInfo.getServiceName() == null || serviceInfo.getServiceName().isEmpty()) {
            throw new IllegalArgumentException("Service name cannot be empty");
        }
        if (serviceInfo.getServiceType() == null || serviceInfo.getServiceType().isEmpty()) {
            throw new IllegalArgumentException("Service type cannot be empty");
        }
    }

    // AOSP NsdManager#checkServiceInfoForRegistration.
    private static void checkServiceInfoForRegistration(NsdServiceInfo serviceInfo) {
        Objects.requireNonNull(serviceInfo, "NsdServiceInfo cannot be null");
        boolean hasName = serviceInfo.getServiceName() != null && !serviceInfo.getServiceName().isEmpty();
        boolean hasType = serviceInfo.getServiceType() != null && !serviceInfo.getServiceType().isEmpty();
        boolean hasHostname = serviceInfo.getHostname() != null && !serviceInfo.getHostname().isEmpty();
        boolean hasAddresses = !serviceInfo.getHostAddresses().isEmpty();
        if (serviceInfo.getPort() < 0) throw new IllegalArgumentException("Invalid port");
        if ((hasType || hasName || serviceInfo.getPort() > 0)
                && !(hasType && hasName && serviceInfo.getPort() > 0)) {
            throw new IllegalArgumentException("The service type, service name or port is missing");
        }
        if (!hasType && !hasHostname) throw new IllegalArgumentException("No service or hostname info");
        if (hasAddresses && !hasHostname) throw new IllegalArgumentException("Host addresses without hostname");
    }

    private static void checkProtocol(int protocolType) {
        if (protocolType != PROTOCOL_DNS_SD) {
            throw new IllegalArgumentException("Unsupported protocol");
        }
    }
}
