/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.UUID;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * Verified Android App Links (docs/app-links.md): per-package domain verification state,
 * the user's link-handling choices, and the approval each package has for a web host,
 * as Android 12+'s {@code com.android.server.pm.verify.domain.DomainVerificationService}
 * keeps them. Gesher is its own verifier: a host's Digital Asset Links statement list
 * ({@link AppLinkVerifier}) decides each {@code autoVerify} domain.
 *
 * <p>State belongs to an exact installed package record. Until the record now installed
 * has been reconciled (declared domains and verified signer read), it has no approval, so
 * a replaced or newly booted package never borrows an earlier record's verification. An
 * update by the same signer, or by a signer its proof-of-rotation lineage continues, keeps
 * results and user choices until re-verification answers; any other signer change discards
 * them. Uninstalling removes the record.
 *
 * <p>Network work is shared fairly: a few workers take one domain at a time from a queue of
 * packages, and each package has a time budget per round, so a package whose hosts never
 * answer cannot keep other packages unverified.
 *
 * <p>Plain Java on purpose: the package and network boundaries are interfaces, so the
 * persistence and verification rules are host-testable. Under this object's monitor it
 * only reads the package manager's published record identity ({@link Packages#current},
 * which takes no lock); it never enters the package manager's monitor, reads an APK or
 * uses the network while holding it.
 */
public final class DomainVerifications {
    // DomainVerificationState / DomainVerificationInfo values Gesher records.
    public static final int STATE_NO_RESPONSE = 0;
    public static final int STATE_SUCCESS = 1;
    public static final int STATE_FIRST_VERIFIER_DEFINED = 1024;
    /** Gesher's verifier: the statement list does not grant the package and its signer. */
    public static final int STATE_NOT_GRANTED = STATE_FIRST_VERIFIER_DEFINED;
    /** The host answered without a usable statement list (status, redirect, type, size, syntax). */
    public static final int STATE_INVALID_RESPONSE = STATE_FIRST_VERIFIER_DEFINED + 1;
    /** The host could not be reached (network, name, TLS, timeout or server error); retried. */
    public static final int STATE_UNREACHABLE = STATE_FIRST_VERIFIER_DEFINED + 2;
    /** Not requested: the domain is not a public DNS name Gesher can ask, or no verified signer. */
    public static final int STATE_NOT_REQUESTED = STATE_FIRST_VERIFIER_DEFINED + 3;
    /** Refused: the host's address is not a public internet address (loopback, private, local). */
    public static final int STATE_NON_PUBLIC_ADDRESS = STATE_FIRST_VERIFIER_DEFINED + 4;

    // DomainVerificationManagerInternal approval levels, reduced to the ones Gesher grants.
    public static final int APPROVAL_NONE = 0;
    public static final int APPROVAL_SELECTION = 1;
    public static final int APPROVAL_VERIFIED = 2;

    // DomainVerificationUserState.DOMAIN_STATE_* and DomainVerificationManager results.
    public static final int DOMAIN_STATE_NONE = 0, DOMAIN_STATE_SELECTED = 1, DOMAIN_STATE_VERIFIED = 2;
    public static final int STATUS_OK = 0, ERROR_DOMAIN_SET_ID_INVALID = 1, ERROR_UNKNOWN_DOMAIN = 2,
            ERROR_UNABLE_TO_APPROVE = 3;

    /** Retry delays after an unreachable host, then none until the next boot or update. */
    static final long[] RETRY_SECONDS = {60, 5 * 60, 30 * 60, 2 * 60 * 60, 6 * 60 * 60};
    /** At most this many domains of one package are verified (AOSP bounds collection too). */
    public static final int MAX_VERIFIED_DOMAINS = 256;
    /** Network workers shared by every package. */
    static final int WORKERS = 4;
    /** Network time one package may use per round before the rest waits for its retry. */
    static final long PACKAGE_BUDGET_NANOS = TimeUnit.SECONDS.toNanos(90);

    private static final String MAGIC = "gesher-domain-verification 1";
    private static final long MAX_FILE_BYTES = 8L * 1024 * 1024;

    /** What the installed package declares: from its manifest and verified signer. */
    public static final class Declared {
        public final Object code;
        public final long version;
        public final Set<String> webDomains;
        public final Set<String> autoVerifyDomains;
        public final List<String> signers;
        /** Certificates of the verified proof-of-rotation lineage, including the current one. */
        public final Set<String> lineage;

        public Declared(Object code, long version, Collection<String> webDomains,
                Collection<String> autoVerifyDomains, Collection<String> signers) {
            this(code, version, webDomains, autoVerifyDomains, signers, List.of());
        }

        /**
         * {@code code} identifies the installed package record (compared by reference);
         * {@code signers} and {@code lineage} are SHA-256 certificate fingerprints, as asset
         * links write them.
         */
        public Declared(Object code, long version, Collection<String> webDomains,
                Collection<String> autoVerifyDomains, Collection<String> signers,
                Collection<String> lineage) {
            this.code = java.util.Objects.requireNonNull(code);
            this.version = version;
            this.webDomains = Collections.unmodifiableSet(new TreeSet<>(webDomains));
            Set<String> auto = new TreeSet<>(autoVerifyDomains);
            auto.retainAll(this.webDomains);
            this.autoVerifyDomains = Collections.unmodifiableSet(auto);
            this.signers = List.copyOf(new TreeSet<>(signers));
            this.lineage = Collections.unmodifiableSet(new TreeSet<>(lineage));
        }
    }

    /** The package manager, as domain verification sees it. */
    public interface Packages {
        /** The installed record's identity (compared by reference), or null. Takes no lock. */
        Object current(String packageName);
        /** What the currently installed record declares, or null. May read the APK. */
        Declared declare(String packageName);
        /** The installed package names, now. */
        Collection<String> installed();
    }

    /** Decides one domain for a package and its signers. */
    public interface Verifier {
        /** STATE_SUCCESS or one of Gesher's verifier-defined states. */
        int verify(String domain, String packageName, List<String> signers);
    }

    /** A scheduled task that can be withdrawn before it runs. */
    public interface Cancellable {
        void cancel();
    }

    /** Runs verification work later; production uses a small daemon pool. */
    public interface Scheduler {
        Cancellable schedule(Runnable task, long delaySeconds);
    }

    private static final class Record {
        final String packageName;
        UUID id;
        long version;
        List<String> signers = List.of();
        boolean linkHandlingAllowed = true;
        final Map<String, Integer> states = new TreeMap<>();
        final Set<String> selected = new TreeSet<>();
        Set<String> web = Set.of();
        Object code; // the installed record the state was reconciled against
        long generation;
        final Set<String> pending = new TreeSet<>();
        final Set<String> attempted = new TreeSet<>(); // this round
        final Set<String> inFlight = new TreeSet<>();
        long roundNanos;
        boolean roundFinished; // finishRound ran and no domain was taken since
        final Map<String, Long> lastAttempt = new java.util.HashMap<>();
        int retries;
        Cancellable retry;

        Record(String packageName, UUID id) {
            this.packageName = packageName;
            this.id = id;
        }

        boolean persistent() {
            return !states.isEmpty() || !selected.isEmpty() || !linkHandlingAllowed;
        }

        /**
         * The least recently attempted pending domain not yet tried this round, so that
         * domains whose hosts never answer cannot starve the ones after them.
         */
        String next() {
            String best = null;
            long bestAt = Long.MAX_VALUE;
            for (String domain : pending) {
                if (attempted.contains(domain) || inFlight.contains(domain)) continue;
                long at = lastAttempt.getOrDefault(domain, Long.MIN_VALUE);
                if (best == null || at < bestAt) {
                    best = domain;
                    bestAt = at;
                }
            }
            return best;
        }

        void cancelRetry() {
            if (retry != null) {
                retry.cancel();
                retry = null;
            }
        }
    }

    /** An owner of a domain, for DomainVerificationManager.getOwnersForDomain. */
    public record Owner(String packageName, boolean overrideable) { }

    /** A package's verification and user state at one moment. */
    public record Snapshot(UUID id, String packageName, boolean linkHandlingAllowed,
            Map<String, Integer> verification, Map<String, Integer> user) { }

    private final Packages mPackages;
    private final Verifier mVerifier;
    private final File mFile; // null: transient (standalone tools)
    private final Scheduler mScheduler;
    private final Map<String, Record> mRecords = new TreeMap<>(); // guarded by this
    private final ArrayDeque<String> mReady = new ArrayDeque<>(); // guarded by this
    private int mWorkers; // guarded by this
    private long mAttemptClock; // guarded by this
    // A package's time per round; the host contracts shorten it to exercise rotation.
    long mPackageBudgetNanos = PACKAGE_BUDGET_NANOS;
    private boolean mLoaded; // guarded by this
    private boolean mStarted; // guarded by this

    public DomainVerifications(Packages packages, Verifier verifier, File file, Scheduler scheduler) {
        mPackages = java.util.Objects.requireNonNull(packages);
        mVerifier = java.util.Objects.requireNonNull(verifier);
        mFile = file;
        mScheduler = scheduler;
    }

    /** A small daemon pool for every package's verification, created on first use. */
    public static Scheduler daemonScheduler() {
        return new Scheduler() {
            private ScheduledExecutorService mExecutor;

            @Override public synchronized Cancellable schedule(Runnable task, long delaySeconds) {
                if (mExecutor == null) {
                    ScheduledThreadPoolExecutor executor = new ScheduledThreadPoolExecutor(WORKERS, runnable -> {
                        Thread thread = new Thread(runnable, "gesher-app-links");
                        thread.setDaemon(true);
                        return thread;
                    });
                    executor.setRemoveOnCancelPolicy(true);
                    mExecutor = executor;
                }
                ScheduledFuture<?> future = mExecutor.schedule(task, delaySeconds, TimeUnit.SECONDS);
                return () -> future.cancel(false);
            }
        };
    }

    // ---- Lifecycle -------------------------------------------------------------------

    /**
     * Loads the durable state, reconciles every installed package with its install record
     * (so approvals that need no request apply at once) and only then queues network work.
     */
    public void start() {
        Set<String> installed = new TreeSet<>(mPackages.installed());
        synchronized (this) {
            load();
            mStarted = true;
            // Uninstalled while Gesher was not running (or before this state existed).
            if (mRecords.keySet().retainAll(installed)) persist();
        }
        for (String name : installed) {
            try {
                attach(name);
            } catch (RuntimeException failure) {
                System.err.println("gesher app-links: cannot read " + name + ": " + failure);
            }
        }
        synchronized (this) {
            for (String name : installed) {
                Record record = mRecords.get(name);
                if (record != null && !record.pending.isEmpty()) ready(name);
            }
        }
    }

    /**
     * A completed install or update: reconcile with the new record now (no network), drop
     * any retry still waiting for the old record, and queue verification.
     */
    public void packageChanged(String packageName) {
        Record record = attach(packageName);
        synchronized (this) {
            if (record == null || mRecords.get(packageName) != record) return;
            record.cancelRetry();
            if (!record.pending.isEmpty()) ready(packageName);
        }
    }

    /**
     * A completed uninstall of {@code removed}: its verification and the user's choices are
     * revoked, unless the record already belongs to a newer installation.
     */
    public synchronized void packageRemoved(String packageName, Object removed) {
        load();
        Record record = mRecords.get(packageName);
        if (record == null) return;
        Object now = mPackages.current(packageName);
        if (now != null && record.code == now && record.code != removed) return;
        record.cancelRetry();
        mReady.remove(packageName);
        mRecords.remove(packageName);
        persist();
    }

    // Under this monitor: queue a package for a worker, starting workers up to WORKERS.
    private void ready(String packageName) {
        if (!mStarted || mScheduler == null) return;
        if (!mReady.contains(packageName)) mReady.addLast(packageName);
        startWorkers();
    }

    // Under this monitor: start workers for queued packages, up to WORKERS.
    private void startWorkers() {
        if (!mStarted || mScheduler == null) return;
        while (mWorkers < WORKERS && mWorkers < mReady.size()) {
            mWorkers++;
            try {
                mScheduler.schedule(this::work, 0);
            } catch (RuntimeException failure) {
                mWorkers--;
                System.err.println("gesher app-links: cannot schedule verification: " + failure);
                return;
            }
        }
    }

    private void work() {
        boolean counted = true;
        try {
            while (true) {
                String packageName;
                synchronized (this) {
                    packageName = mReady.pollFirst();
                    if (packageName == null) {
                        mWorkers--;
                        counted = false;
                        return;
                    }
                }
                try {
                    step(packageName, true);
                } catch (RuntimeException failure) {
                    System.err.println("gesher app-links: verification of " + packageName + " failed: " + failure);
                }
            }
        } finally {
            // Even an Error leaves the worker count right, and queued packages still run.
            if (counted) {
                synchronized (this) {
                    mWorkers--;
                    startWorkers();
                }
            }
        }
    }

    // ---- Reconciliation --------------------------------------------------------------

    /**
     * Brings the record in line with the installed package. Returns null when the package
     * is not installed (and drops its state). Reads the APK outside this monitor.
     */
    private Record attach(String packageName) {
        Object code = mPackages.current(packageName);
        synchronized (this) {
            load();
            Record record = mRecords.get(packageName);
            if (code != null && record != null && record.code == code) return record;
        }
        Declared declared = code == null ? null : mPackages.declare(packageName);
        synchronized (this) {
            Object now = mPackages.current(packageName);
            Record record = mRecords.get(packageName);
            if (now == null) {
                if (record != null) {
                    record.cancelRetry();
                    mRecords.remove(packageName);
                    persist();
                }
                return null;
            }
            if (record != null && record.code == now) return record;
            // Replaced while it was read: the newer record's own job reconciles it.
            if (declared == null || declared.code != now) return null;
            reconcile(packageName, record, declared);
            persist();
            return mRecords.get(packageName);
        }
    }

    private void reconcile(String packageName, Record record, Declared declared) {
        boolean first = record == null;
        boolean update = !first && (record.code != null || record.version != declared.version);
        if (first) record = new Record(packageName, UUID.randomUUID());
        record.cancelRetry();
        if (!record.signers.equals(declared.signers)) {
            // An empty earlier set recorded nothing signer-bound. A proof-of-rotation
            // lineage that contains every earlier signer continues the same publisher.
            boolean continuous = record.signers.isEmpty() || declared.lineage.containsAll(record.signers);
            if (!continuous) {
                // Another publisher: its predecessor's attestations and the user's choices
                // for it do not carry over.
                System.err.println("gesher app-links: " + packageName
                        + " signer changed; domain verification and choices reset");
                record.states.clear();
                record.selected.clear();
                record.linkHandlingAllowed = true;
            }
            update = true;
        }
        if (update) {
            // DomainVerificationInfo's identifier changes whenever the package is updated.
            record.id = UUID.randomUUID();
        }
        record.states.keySet().retainAll(declared.autoVerifyDomains);
        int count = 0;
        for (String domain : declared.autoVerifyDomains) {
            if (count++ >= MAX_VERIFIED_DOMAINS) break;
            record.states.putIfAbsent(domain, STATE_NO_RESPONSE);
        }
        record.selected.retainAll(declared.webDomains);
        record.web = declared.webDomains;
        record.signers = declared.signers;
        record.version = declared.version;
        record.code = declared.code;
        record.generation++;
        record.retries = 0;
        record.roundNanos = 0;
        record.pending.clear();
        record.attempted.clear();
        record.inFlight.clear();
        for (Map.Entry<String, Integer> entry : record.states.entrySet()) {
            // A new or updated record re-verifies every domain; a booted one retries the
            // domains that were never verified.
            if (first || update || entry.getValue() != STATE_SUCCESS) record.pending.add(entry.getKey());
        }
        if (record.signers.isEmpty() && !record.pending.isEmpty()) {
            System.err.println("gesher app-links: " + packageName
                    + " has no verified signer; its domains cannot be verified");
            for (String domain : record.pending) record.states.put(domain, STATE_NOT_REQUESTED);
            record.pending.clear();
        }
        mRecords.put(packageName, record);
    }

    // ---- Verification ----------------------------------------------------------------

    private static boolean known(int state) {
        return state == STATE_SUCCESS || state == STATE_NOT_GRANTED || state == STATE_INVALID_RESPONSE
                || state == STATE_UNREACHABLE || state == STATE_NOT_REQUESTED
                || state == STATE_NON_PUBLIC_ADDRESS;
    }

    /**
     * Verifies one pending domain of the package. Returns whether this round has more to
     * do; in queued mode the package goes back to the end of the queue instead.
     */
    private boolean step(String packageName, boolean queued) {
        Record record = attach(packageName);
        if (record == null) return false;
        long generation;
        String domain;
        List<String> signers;
        synchronized (this) {
            generation = record.generation;
            domain = record.next();
            if (domain == null) {
                if (record.inFlight.isEmpty()) finishRound(record);
                return false;
            }
            record.inFlight.add(domain);
            record.lastAttempt.put(domain, ++mAttemptClock);
            record.roundFinished = false;
            signers = record.signers;
        }
        long started = System.nanoTime();
        int state = STATE_UNREACHABLE;
        boolean answered = false;
        try {
            state = mVerifier.verify(domain, packageName, signers);
            answered = true;
        } catch (RuntimeException failure) {
            System.err.println("gesher app-links: " + domain + " for " + packageName + ": " + failure);
            state = STATE_UNREACHABLE;
            answered = true;
        } finally {
            if (!answered) {
                // An Error: release the domain, count it as this round's attempt and let
                // the round end normally, so the package retries instead of stalling.
                synchronized (this) {
                    record.inFlight.remove(domain);
                    if (mRecords.get(packageName) == record && record.generation == generation) {
                        record.attempted.add(domain);
                        if (record.next() == null && record.inFlight.isEmpty()) finishRound(record);
                        else if (queued) ready(packageName);
                    }
                }
            }
        }
        if (!known(state)) state = STATE_UNREACHABLE;
        long spent = System.nanoTime() - started;
        synchronized (this) {
            record.inFlight.remove(domain);
            if (mRecords.get(packageName) != record || record.generation != generation) return false;
            Integer previous = record.states.get(domain);
            if (previous == null) {
                record.pending.remove(domain);
            } else {
                record.attempted.add(domain);
                if (state == STATE_UNREACHABLE) {
                    // An unreachable host is no answer: a verification of this publisher's
                    // package stays until the host answers otherwise.
                    if (previous != STATE_SUCCESS) record.states.put(domain, state);
                } else {
                    record.pending.remove(domain);
                    record.states.put(domain, state);
                }
            }
            record.roundNanos += spent;
            boolean more = record.next() != null && record.roundNanos < mPackageBudgetNanos;
            if (!more && record.inFlight.isEmpty()) finishRound(record);
            persist();
            if (more && queued) ready(packageName);
            return more;
        }
    }

    // Under this monitor: the round is over; what is still pending waits for a retry.
    private void finishRound(Record record) {
        if (record.pending.isEmpty()) {
            record.attempted.clear();
            record.roundNanos = 0;
            record.cancelRetry();
            record.retries = 0;
            record.roundFinished = true;
            return;
        }
        // Concurrent workers may both see the round end: it ends, and schedules one retry, once.
        if (record.roundFinished) return;
        record.roundFinished = true;
        record.attempted.clear();
        record.roundNanos = 0;
        record.cancelRetry();
        if (!mStarted || mScheduler == null || record.retries >= RETRY_SECONDS.length) return;
        long generation = record.generation;
        String packageName = record.packageName;
        try {
            record.retry = mScheduler.schedule(() -> {
                synchronized (this) {
                    if (mRecords.get(packageName) != record || record.generation != generation) return;
                    record.retry = null;
                    ready(packageName);
                }
            }, RETRY_SECONDS[record.retries++]);
        } catch (RuntimeException failure) {
            System.err.println("gesher app-links: cannot schedule a retry for " + packageName + ": " + failure);
        }
    }

    /** Reconciles the package and verifies this round's pending domains on this thread. */
    public void verify(String packageName) {
        while (step(packageName, false)) { }
    }

    // ---- Queries ---------------------------------------------------------------------

    private static boolean matches(String domain, String host) {
        if (domain.startsWith("*.")) {
            String suffix = domain.substring(1); // ".example.com": subdomains only, as filters match
            return host.length() > suffix.length() && host.endsWith(suffix);
        }
        return domain.equals(host);
    }

    private static int level(Record record, String host) {
        if (!record.linkHandlingAllowed) return APPROVAL_NONE;
        for (Map.Entry<String, Integer> entry : record.states.entrySet()) {
            if (entry.getValue() == STATE_SUCCESS
                    && (entry.getKey().equals(host) || matches(entry.getKey(), host))) {
                return APPROVAL_VERIFIED;
            }
        }
        for (String domain : record.selected) {
            if (domain.equals(host) || matches(domain, host)) return APPROVAL_SELECTION;
        }
        return APPROVAL_NONE;
    }

    /**
     * The approval {@code packageName} has for {@code host} now. Cheap: never reads an APK
     * or the network; a record that is not yet reconciled with the installed package, or
     * state that is not yet loaded, has none.
     */
    public int approval(String packageName, String host) {
        if (packageName == null || host == null) return APPROVAL_NONE;
        Object code = mPackages.current(packageName);
        synchronized (this) {
            if (!mLoaded || code == null) return APPROVAL_NONE;
            Record record = mRecords.get(packageName);
            return record == null || record.code != code ? APPROVAL_NONE : level(record, host);
        }
    }

    /** The package's state, reconciled with its installed record; null if not installed. */
    public Snapshot snapshot(String packageName) {
        Record record = attach(packageName);
        if (record == null) return null;
        synchronized (this) {
            Map<String, Integer> user = new TreeMap<>();
            for (String domain : record.web) {
                Integer state = record.states.get(domain);
                user.put(domain, state != null && state == STATE_SUCCESS ? DOMAIN_STATE_VERIFIED
                        : record.selected.contains(domain) ? DOMAIN_STATE_SELECTED : DOMAIN_STATE_NONE);
            }
            return new Snapshot(record.id, packageName, record.linkHandlingAllowed,
                    new TreeMap<>(record.states), user);
        }
    }

    private List<Record> attachedRecords() {
        for (String name : mPackages.installed()) attach(name);
        List<Record> result = new ArrayList<>();
        synchronized (this) {
            for (Record record : mRecords.values()) {
                if (record.code != null && record.code == mPackages.current(record.packageName)) {
                    result.add(record);
                }
            }
        }
        return result;
    }

    /** Packages with domains to verify (queryValidVerificationPackageNames). */
    public List<String> verifiablePackages() {
        List<String> result = new ArrayList<>();
        for (Record record : attachedRecords()) {
            synchronized (this) { if (!record.states.isEmpty()) result.add(record.packageName); }
        }
        return result;
    }

    /** The approved handlers of {@code domain}: verified first, then the user's selection. */
    public List<Owner> owners(String domain) {
        List<Record> records = attachedRecords();
        List<Owner> verified = new ArrayList<>(), selected = new ArrayList<>();
        synchronized (this) {
            for (Record record : records) {
                int level = level(record, domain);
                if (level == APPROVAL_VERIFIED) verified.add(new Owner(record.packageName, false));
                else if (level == APPROVAL_SELECTION) selected.add(new Owner(record.packageName, true));
            }
        }
        verified.addAll(selected);
        return verified;
    }

    private Record byId(UUID id) {
        for (Record record : attachedRecords()) {
            synchronized (this) { if (record.id.equals(id)) return record; }
        }
        return null;
    }

    /** A verifier's result for some of the package's autoVerify domains. */
    public int setStatus(UUID id, Set<String> domains, int state) {
        Record record = byId(id);
        synchronized (this) {
            if (record == null || mRecords.get(record.packageName) != record) return ERROR_DOMAIN_SET_ID_INVALID;
            if (!record.states.keySet().containsAll(domains)) return ERROR_UNKNOWN_DOMAIN;
            for (String domain : domains) {
                record.states.put(domain, state);
                record.pending.remove(domain);
            }
            persist();
            return STATUS_OK;
        }
    }

    /** The user's choice to open {@code domains} in this package (or not). */
    public int setSelection(UUID id, Set<String> domains, boolean enabled) {
        Record record = byId(id);
        List<Record> others = attachedRecords();
        synchronized (this) {
            if (record == null || mRecords.get(record.packageName) != record) return ERROR_DOMAIN_SET_ID_INVALID;
            if (!record.web.containsAll(domains)) return ERROR_UNKNOWN_DOMAIN;
            if (enabled) {
                for (Record other : others) {
                    if (other == record) continue;
                    for (String domain : domains) {
                        // A domain another app has verified is not the user's to reassign
                        // here; they can turn that app's link handling off instead.
                        if (level(other, domain) == APPROVAL_VERIFIED) return ERROR_UNABLE_TO_APPROVE;
                    }
                }
                for (Record other : others) {
                    if (other != record) other.selected.removeAll(domains);
                }
                record.selected.addAll(domains);
            } else {
                record.selected.removeAll(domains);
            }
            persist();
            return STATUS_OK;
        }
    }

    /** Whether the package may open any of its links ("Open supported links"). */
    public boolean setLinkHandlingAllowed(String packageName, boolean allowed) {
        Record record = attach(packageName);
        if (record == null) return false;
        synchronized (this) {
            if (mRecords.get(packageName) != record) return false;
            record.linkHandlingAllowed = allowed;
            persist();
            return true;
        }
    }

    // ---- Persistence -----------------------------------------------------------------

    private void load() {
        if (mLoaded) return;
        mLoaded = true;
        if (mFile == null || !mFile.isFile()) return;
        try {
            Map<String, Record> read = read(mFile);
            mRecords.putAll(read);
        } catch (IOException | RuntimeException failure) {
            // Unreadable state grants nothing: every package verifies again.
            System.err.println("gesher app-links: ignoring unreadable " + mFile + ": " + failure);
            mRecords.clear();
        }
    }

    private static boolean token(String value) {
        if (value.isEmpty() || value.length() > 1024) return false;
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c <= ' ' || c > '~') return false;
        }
        return true;
    }

    /**
     * A stored name in printable ASCII, reversibly: every byte of its UTF-8 form outside
     * '!'..'~', and '%' itself, is written as %XX. Declared domains may be Unicode
     * (an internationalized name as written in the manifest).
     */
    static String encode(String value) {
        StringBuilder out = new StringBuilder(value.length());
        for (byte b : value.getBytes(StandardCharsets.UTF_8)) {
            int c = b & 0xff;
            if (c > ' ' && c <= '~' && c != '%') out.append((char) c);
            else out.append('%').append(Character.forDigit(c >> 4, 16)).append(Character.forDigit(c & 15, 16));
        }
        return out.toString();
    }

    static String decode(String value) throws IOException {
        if (!token(value)) throw new IOException("not a stored name");
        ByteArrayOutputStream out = new ByteArrayOutputStream(value.length());
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c != '%') { out.write(c); continue; }
            if (i + 2 >= value.length()) throw new IOException("truncated escape");
            int high = Character.digit(value.charAt(i + 1), 16), low = Character.digit(value.charAt(i + 2), 16);
            if (high < 0 || low < 0) throw new IOException("bad escape");
            out.write(high << 4 | low);
            i += 2;
        }
        java.nio.charset.CharsetDecoder strict = StandardCharsets.UTF_8.newDecoder()
                .onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                .onUnmappableCharacter(java.nio.charset.CodingErrorAction.REPORT);
        String decoded = strict.decode(java.nio.ByteBuffer.wrap(out.toByteArray())).toString();
        if (decoded.isEmpty()) throw new IOException("empty name");
        return decoded;
    }

    private static Map<String, Record> read(File file) throws IOException {
        byte[] bytes;
        try (InputStream in = new FileInputStream(file)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            int count;
            while ((count = in.read(buffer)) > 0) {
                if (out.size() + count > MAX_FILE_BYTES) throw new IOException("too large");
                out.write(buffer, 0, count);
            }
            bytes = out.toByteArray();
        }
        String[] lines = new String(bytes, StandardCharsets.UTF_8).split("\n", -1);
        if (lines.length < 2 || !lines[0].equals(MAGIC) || !lines[lines.length - 1].isEmpty()) {
            throw new IOException("not a domain verification file");
        }
        // A malformed record is dropped on its own (that package verifies again); the
        // other packages keep their verification and the user's choices.
        Map<String, Record> result = new TreeMap<>();
        Set<String> dropped = new TreeSet<>();
        Record current = null;
        boolean skipping = false;
        for (int i = 1; i < lines.length - 1; i++) {
            String[] fields = lines[i].split(" ", -1);
            boolean header = fields[0].equals("package");
            if (!header && skipping) continue;
            try {
                if (header) {
                    current = null;
                    skipping = false;
                }
                parseLine(fields, i, result, current);
                if (header) current = result.get(decode(fields[1]));
            } catch (IOException | RuntimeException bad) {
                System.err.println("gesher app-links: dropping an unreadable record (line " + (i + 1) + "): " + bad);
                if (current != null) {
                    result.remove(current.packageName);
                    dropped.add(current.packageName);
                } else if (header && fields.length > 1) {
                    try { dropped.add(decode(fields[1])); } catch (IOException ignored) { }
                }
                current = null;
                skipping = true;
            }
        }
        // A package with a duplicated or unreadable record keeps none of them.
        for (String name : dropped) result.remove(name);
        return result;
    }

    private static void parseLine(String[] fields, int i, Map<String, Record> result, Record current)
            throws IOException {
        {
            for (String field : fields) if (!token(field)) throw new IOException("line " + (i + 1));
            switch (fields[0]) {
                case "package" -> {
                    if (fields.length != 6) throw new IOException("line " + (i + 1));
                    current = new Record(decode(fields[1]), UUID.fromString(fields[2]));
                    current.version = Long.parseLong(fields[3]);
                    current.linkHandlingAllowed = switch (fields[4]) {
                        case "1" -> true;
                        case "0" -> false;
                        default -> throw new IOException("line " + (i + 1));
                    };
                    current.signers = fields[5].equals("-") ? List.of()
                            : List.copyOf(new TreeSet<>(List.of(fields[5].split(","))));
                    if (result.containsKey(current.packageName)) {
                        Record first = result.remove(current.packageName);
                        throw new IOException("duplicate record for " + first.packageName);
                    }
                    result.put(current.packageName, current);
                }
                case "verified" -> {
                    if (current == null || fields.length != 3) throw new IOException("line " + (i + 1));
                    int state = Integer.parseInt(fields[2]);
                    if (state != STATE_NO_RESPONSE && state != STATE_SUCCESS
                            && state < STATE_FIRST_VERIFIER_DEFINED) {
                        throw new IOException("line " + (i + 1));
                    }
                    current.states.put(decode(fields[1]), state);
                }
                case "selected" -> {
                    if (current == null || fields.length != 2) throw new IOException("line " + (i + 1));
                    current.selected.add(decode(fields[1]));
                }
                default -> throw new IOException("line " + (i + 1));
            }
        }
    }

    private void persist() {
        if (mFile == null) return;
        StringBuilder out = new StringBuilder(MAGIC).append('\n');
        for (Record record : mRecords.values()) {
            if (!record.persistent()) continue;
            out.append("package ").append(encode(record.packageName)).append(' ').append(record.id)
                    .append(' ').append(record.version).append(' ')
                    .append(record.linkHandlingAllowed ? '1' : '0').append(' ')
                    .append(record.signers.isEmpty() ? "-" : String.join(",", record.signers)).append('\n');
            for (Map.Entry<String, Integer> entry : record.states.entrySet()) {
                out.append("verified ").append(encode(entry.getKey())).append(' ').append(entry.getValue()).append('\n');
            }
            for (String domain : record.selected) out.append("selected ").append(encode(domain)).append('\n');
        }
        File directory = mFile.getAbsoluteFile().getParentFile();
        File temporary = new File(directory, mFile.getName() + ".tmp");
        try {
            Files.createDirectories(directory.toPath());
            try (FileOutputStream stream = new FileOutputStream(temporary)) {
                stream.write(out.toString().getBytes(StandardCharsets.UTF_8));
                stream.getFD().sync();
            }
            Files.move(temporary.toPath(), mFile.toPath(), StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE);
        } catch (IOException failure) {
            // The in-memory state stays authoritative for this boot; the next change retries.
            System.err.println("gesher app-links: cannot write " + mFile + ": " + failure);
            temporary.delete();
        }
    }

    /** For tests: the records that would be written, by package. */
    synchronized Map<String, String> describe() {
        Map<String, String> result = new HashMap<>();
        for (Record record : mRecords.values()) {
            result.put(record.packageName, record.id + " " + record.linkHandlingAllowed + " "
                    + record.signers + " " + record.states + " " + record.selected);
        }
        return result;
    }
}
