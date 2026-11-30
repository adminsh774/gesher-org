/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityManager;
import android.app.PendingIntent;
import android.content.IIntentReceiver;
import android.content.IIntentSender;
import android.content.Intent;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.RemoteCallbackList;
import android.os.RemoteException;

import com.android.internal.os.IResultReceiver;

import java.util.ArrayList;
import java.util.List;
import java.util.Objects;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.function.BooleanSupplier;

/**
 * PendingIntents, lite (PendingIntentController and PendingIntentRecord): the system
 * server keeps one IIntentSender per key (type, package, request code, the intent as
 * {@code Intent.filterEquals} sees it), as PendingIntent.getActivity/getBroadcast/getService
 * ask for, with FLAG_NO_CREATE, FLAG_CANCEL_CURRENT, FLAG_UPDATE_CURRENT and FLAG_ONE_SHOT.
 * Sending one starts its activity, sends its broadcast or starts its service as its
 * creator would. Real apps create them as they start (alarms, notifications, sync
 * schedulers; docs/e2e.md); before, getIntentSenderWithFeature answered null and
 * AlarmManager.cancel(null) threw.
 */
final class PendingIntents {
    private final ActivityManagerService mAm;
    private final PackageManagerService mPm;
    private final CallerIdentity mCallers;
    private final java.util.Map<ApkPackage, String> mCodeIdentities = new java.util.WeakHashMap<>();
    private final List<Record> mRecords = new ArrayList<>();
    private final ExecutorService mCancelCallbacks = Executors.newSingleThreadExecutor(task -> {
        Thread thread = new Thread(task, "pending-intent-cancel");
        thread.setDaemon(true);
        return thread;
    });
    private Runnable mBeforeRecordLock; // Server-local race fixture; never a Binder option.
    private Runnable mBeforeSendDispatch; // Server-local race fixture, outside the records lock.

    PendingIntents(ActivityManagerService am, PackageManagerService pm) {
        mAm = am;
        mPm = pm;
        mCallers = am.callers();
        pm.onPackageRemoval(this::packageRemoved);
    }

    private void packageRemoved(String name) {
        List<RemoteCallbackList<IResultReceiver>> callbacks = new ArrayList<>();
        synchronized (mRecords) {
            for (Record record : new ArrayList<>(mRecords)) {
                if (name.equals(record.packageName)) callbacks.add(cancelLocked(record));
            }
        }
        for (RemoteCallbackList<IResultReceiver> listeners : callbacks) dispatchCancelled(listeners);
    }

    /** A PendingIntent's target in the system server. */
    final class Record extends IIntentSender.Stub {
        final int type;
        final String packageName;
        final int requestCode;
        final int flags;
        final int uid;
        final String creatorIdentity;
        final boolean shareIdentity;
        final Bundle activityOptions;
        final boolean activityOptionsFromSystem;
        Intent[] intents;
        String[] resolvedTypes;
        volatile boolean canceled;
        // Guarded by mRecords; detached exactly once when this record is retired.
        RemoteCallbackList<IResultReceiver> cancelListeners;

        Record(int type, String packageName, int requestCode, Intent[] intents,
                String[] resolvedTypes, int flags, int uid, String creatorIdentity) {
            this(type, packageName, requestCode, intents, resolvedTypes, flags, uid, creatorIdentity, false);
        }

        Record(int type, String packageName, int requestCode, Intent[] intents,
                String[] resolvedTypes, int flags, int uid, String creatorIdentity, boolean shareIdentity) {
            this(type, packageName, requestCode, intents, resolvedTypes, flags, uid, creatorIdentity,
                    shareIdentity, null, false);
        }

        Record(int type, String packageName, int requestCode, Intent[] intents,
                String[] resolvedTypes, int flags, int uid, String creatorIdentity, boolean shareIdentity,
                Bundle options, boolean optionsFromSystem) {
            this.type = type;
            this.packageName = packageName;
            this.requestCode = requestCode;
            this.intents = intents;
            this.resolvedTypes = resolvedTypes;
            this.flags = flags;
            this.uid = uid;
            this.creatorIdentity = creatorIdentity;
            this.shareIdentity = shareIdentity;
            this.activityOptions = options == null ? null : new Bundle(options);
            this.activityOptionsFromSystem = optionsFromSystem;
        }

        boolean sameKey(int type, String packageName, int uid, String identity,
                int requestCode, Intent intent, String resolvedType, int flags) {
            return this.type == type && Objects.equals(this.packageName, packageName)
                    && this.uid == uid && creatorIdentity.equals(identity)
                    && this.flags == flags && Objects.equals(lastResolvedType(), resolvedType)
                    && this.requestCode == requestCode && last().filterEquals(intent);
        }

        Intent last() {
            return intents[intents.length - 1];
        }

        String lastResolvedType() {
            return resolvedTypes == null ? null : resolvedTypes[resolvedTypes.length - 1];
        }

        @Override
        public void send(int code, Intent fillIn, String resolvedType, IBinder allowlistToken,
                IIntentReceiver finishedReceiver, String requiredPermission, Bundle options) {
            PendingIntents.this.sendWithOptions(this, code, fillIn, resolvedType,
                    finishedReceiver, requiredPermission, options);
        }

        @Override
        public String toString() {
            return "PendingIntent{" + typeName(type) + " " + packageName + " "
                    + last().toShortString(false, true, true, false) + "}";
        }
    }

    IIntentSender get(int type, String packageName, int requestCode, Intent[] intents,
            String[] resolvedTypes, int flags) {
        return get(type, packageName, requestCode, intents, resolvedTypes, flags, null);
    }

    IIntentSender get(int type, String packageName, int requestCode, Intent[] intents,
            String[] resolvedTypes, int flags, Bundle options) {
        ApkPackage creator = mPm.get(packageName);
        mCallers.requirePackage(packageName);
        if (mPm.isRemovalPending(packageName)) throw new SecurityException("PendingIntent creator is being removed");
        if (creator == null && !(mCallers.isSystem() && "android".equals(packageName))) {
            throw new SecurityException("Unknown PendingIntent creator");
        }
        int uid = creator == null ? android.os.Process.SYSTEM_UID : creator.uid();
        String identity = creator == null ? "android-system" : codeIdentity(creator);
        if ((flags & PendingIntent.FLAG_IMMUTABLE) != 0 && (flags & PendingIntent.FLAG_MUTABLE) != 0) {
            throw new IllegalArgumentException("Conflicting PendingIntent mutability flags");
        }
        if (intents == null || intents.length == 0) return null;
        if (resolvedTypes != null && resolvedTypes.length != intents.length) {
            throw new IllegalArgumentException("PendingIntent type array does not match its intents");
        }
        Intent[] copies = new Intent[intents.length];
        for (int i = 0; i < intents.length; i++) copies[i] = new Intent(intents[i]);
        boolean noCreate = (flags & PendingIntent.FLAG_NO_CREATE) != 0;
        boolean cancelCurrent = (flags & PendingIntent.FLAG_CANCEL_CURRENT) != 0;
        boolean updateCurrent = (flags & PendingIntent.FLAG_UPDATE_CURRENT) != 0;
        flags &= ~(PendingIntent.FLAG_NO_CREATE | PendingIntent.FLAG_CANCEL_CURRENT
                | PendingIntent.FLAG_UPDATE_CURRENT);
        boolean shareIdentity = sharesIdentity(options);
        boolean optionsFromSystem = mCallers.isSystem();
        Runnable beforeLock = mBeforeRecordLock;
        if (beforeLock != null) beforeLock.run();
        RemoteCallbackList<IResultReceiver> callbacks = null;
        Record result;
        synchronized (mRecords) {
            if (mPm.isRemovalPending(packageName) || mPm.get(packageName) != creator) {
                throw new SecurityException("PendingIntent creator changed before publication");
            }
            Record existing = null;
            for (Record r : mRecords) {
                if (!r.canceled && r.sameKey(type, packageName, uid, identity, requestCode,
                        copies[copies.length - 1], resolvedTypes == null ? null
                                : resolvedTypes[resolvedTypes.length - 1], flags)) {
                    existing = r;
                    break;
                }
            }
            if (existing != null) {
                if (cancelCurrent) {
                    callbacks = cancelLocked(existing);
                } else {
                    if (updateCurrent) {
                        // The key's final intent retains flags and other non-extra
                        // state; only the preceding activity stack is replaced.
                        Intent last = existing.last();
                        last.replaceExtras(copies[copies.length - 1]);
                        copies[copies.length - 1] = last;
                        existing.intents = copies;
                        existing.resolvedTypes = resolvedTypes == null ? null : resolvedTypes.clone();
                    }
                    return existing;
                }
            }
            if (noCreate) {
                result = existing;
            } else {
                result = new Record(type, packageName, requestCode, copies,
                        resolvedTypes == null ? null : resolvedTypes.clone(), flags, uid, identity,
                        shareIdentity, options, optionsFromSystem);
                mRecords.add(result);
            }
        }
        dispatchCancelled(callbacks);
        return result;
    }

    Record record(IIntentSender sender) {
        if (!(sender instanceof Record)) return null;
        synchronized (mRecords) { return mRecords.contains(sender) ? (Record) sender : null; }
    }

    void cancel(IIntentSender sender) {
        Record r = record(sender);
        if (r == null) return;
        requireCreator(r);
        RemoteCallbackList<IResultReceiver> callbacks;
        synchronized (mRecords) {
            callbacks = cancelLocked(r);
        }
        dispatchCancelled(callbacks);
    }

    boolean registerCancelListener(IIntentSender sender, IResultReceiver receiver) {
        synchronized (mRecords) {
            Record r = record(sender);
            if (r == null || r.canceled) return false;
            if (r.cancelListeners == null) r.cancelListeners = new RemoteCallbackList<>();
            r.cancelListeners.register(receiver);
            return true;
        }
    }

    void unregisterCancelListener(IIntentSender sender, IResultReceiver receiver) {
        synchronized (mRecords) {
            Record r = record(sender);
            if (r != null && r.cancelListeners != null) r.cancelListeners.unregister(receiver);
        }
    }

    /** Guarded by mRecords. A replacement token can never inherit these listeners. */
    private RemoteCallbackList<IResultReceiver> cancelLocked(Record r) {
        if (r.canceled) return null;
        r.canceled = true;
        mRecords.remove(r);
        RemoteCallbackList<IResultReceiver> callbacks = r.cancelListeners;
        r.cancelListeners = null;
        return callbacks;
    }

    private void dispatchCancelled(RemoteCallbackList<IResultReceiver> callbacks) {
        if (callbacks == null) return;
        mCancelCallbacks.execute(() -> {
            List<IResultReceiver> targets = new ArrayList<>();
            try {
                int count = callbacks.beginBroadcast();
                try {
                    for (int i = 0; i < count; i++) targets.add(callbacks.getBroadcastItem(i));
                } finally { callbacks.finishBroadcast(); }
            } finally { callbacks.kill(); }
            for (IResultReceiver target : targets) {
                try { target.send(android.app.Activity.RESULT_CANCELED, null); }
                catch (RemoteException | RuntimeException failed) {
                    SystemServer.log("PendingIntent cancellation listener unavailable: "
                            + failed.getClass().getSimpleName());
                }
            }
        });
    }

    void requireCreator(Record r) {
        if (!mCallers.isSystem()) {
            mCallers.requirePackage(r.packageName);
            if (mCallers.callerUid() != r.uid) throw new SecurityException("PendingIntent creator UID changed");
        }
    }

    /** Fires {@code r} with {@code fillIn} merged into its intent. Returns START_* or 0. */
    int send(Record r, Intent fillIn, String resolvedType) {
        return send(r, fillIn, resolvedType, null);
    }

    int send(Record r, Intent fillIn, String resolvedType, String requiredPermission) {
        return send(r, 0, fillIn, resolvedType, null, requiredPermission, null, null);
    }

    int sendWithOptions(Record r, Intent fillIn, String resolvedType, String requiredPermission,
            Bundle options) {
        return sendWithOptions(r, 0, fillIn, resolvedType, null, requiredPermission, options);
    }

    int sendWithOptions(Record r, int code, Intent fillIn, String resolvedType,
            IIntentReceiver finishedReceiver, String requiredPermission, Bundle options) {
        return send(r, code, fillIn, resolvedType, finishedReceiver, requiredPermission, null, options);
    }

    interface ActivityLaunch {
        int start(String creator, Intent[] intents, String[] resolvedTypes, BooleanSupplier lifetime,
                boolean shareIdentity, Bundle options);
    }

    int sendActivity(IIntentSender target, Intent fillIn, String resolvedType, Bundle options,
            ActivityLaunch launch) {
        return sendActivity(target, fillIn, resolvedType, options, launch, 0, 0);
    }

    /**
     * PendingIntentRecord.sendInner for startActivityIntentSender. Any capability is sent
     * (RemoteViews clicks use it for broadcast PendingIntents); only an activity capability
     * starts an activity, with the caller's result route, and its launch applies the
     * caller's flags. Another capability takes the caller's flags here, only when mutable
     * and never the immutable (URI grant) flags, as sendInner does.
     */
    int sendActivity(IIntentSender target, Intent fillIn, String resolvedType, Bundle options,
            ActivityLaunch launch, int flagsMask, int flagsValues) {
        Record r = record(target);
        if (r == null) return ActivityManager.START_CANCELED;
        if (r.type != ActivityManager.INTENT_SENDER_ACTIVITY) {
            return send(r, 0, fillIn, resolvedType, null, null, null, options, flagsMask, flagsValues);
        }
        return send(r, 0, fillIn, resolvedType, null, null, launch, options);
    }

    private int send(Record r, int code, Intent fillIn, String resolvedType,
            IIntentReceiver finishedReceiver, String requiredPermission,
            ActivityLaunch activityLaunch, Bundle options) {
        return send(r, code, fillIn, resolvedType, finishedReceiver, requiredPermission,
                activityLaunch, options, 0, 0);
    }

    private int send(Record r, int code, Intent fillIn, String resolvedType,
            IIntentReceiver finishedReceiver, String requiredPermission,
            ActivityLaunch activityLaunch, Bundle options, int flagsMask, int flagsValues) {
        final Intent intent;
        final Intent[] activityIntents;
        final String[] activityTypes;
        final Bundle launchOptions;
        final String creatorType;
        final ApkPackage creator;
        final boolean shareIdentity;
        RemoteCallbackList<IResultReceiver> callbacks = null;
        synchronized (mRecords) {
            if (r == null || r.canceled || !mRecords.contains(r)) return ActivityManager.START_CANCELED;
            ApkPackage current = mPm.get(r.packageName);
            boolean valid = current == null ? "android".equals(r.packageName)
                    && r.uid == android.os.Process.SYSTEM_UID && "android-system".equals(r.creatorIdentity)
                    : current.uid() == r.uid && r.creatorIdentity.equals(codeIdentity(current));
            if (!valid || mPm.isRemovalPending(r.packageName)) {
                callbacks = cancelLocked(r);
                creator = null;
                intent = null;
                activityIntents = null;
                activityTypes = null;
                launchOptions = null;
                creatorType = null;
                shareIdentity = false;
            } else {
                creator = current;
                // SafeActivityOptions merges the creator and sender bundles. The
                // public ActivityOptions serializer only emits shareIdentity when
                // true, so either request enables it; updating extras does not
                // replace the original creation options. The creator remains the
                // authenticated identity, even when another app sends the token.
                shareIdentity = r.shareIdentity || sharesIdentity(options);
                intent = new Intent(r.last());
                creatorType = r.lastResolvedType();
                if (r.type == ActivityManager.INTENT_SENDER_ACTIVITY) {
                    // Capture the complete stack under the same lock as UPDATE_CURRENT
                    // and one-shot consumption. Each send owns its mutable copies.
                    activityIntents = new Intent[r.intents.length];
                    for (int i = 0; i < r.intents.length - 1; i++) {
                        activityIntents[i] = new Intent(r.intents[i]);
                    }
                    activityIntents[activityIntents.length - 1] = intent;
                    activityTypes = r.resolvedTypes == null ? new String[r.intents.length] : r.resolvedTypes.clone();
                    launchOptions = r.activityOptions == null ? new Bundle() : new Bundle(r.activityOptions);
                    if (options != null) launchOptions.putAll(options);
                } else {
                    activityIntents = null;
                    activityTypes = null;
                    launchOptions = null;
                }
                // Sending is capability based: a legitimate recipient can consume a
                // one-shot record, but cannot separately cancel or update its creator's PI.
                if ((r.flags & PendingIntent.FLAG_ONE_SHOT) != 0) {
                    callbacks = cancelLocked(r);
                }
            }
        }
        dispatchCancelled(callbacks);
        if (intent == null) return ActivityManager.START_CANCELED;
        String type = creatorType;
        if (fillIn != null && (r.flags & PendingIntent.FLAG_IMMUTABLE) == 0) {
            int changes = intent.fillIn(fillIn, r.flags);
            if ((changes & Intent.FILL_IN_DATA) != 0) type = resolvedType;
        }
        if ((r.flags & PendingIntent.FLAG_IMMUTABLE) == 0 && flagsMask != 0) {
            int mask = flagsMask & ~Intent.IMMUTABLE_FLAGS;
            intent.setFlags((intent.getFlags() & ~mask) | (flagsValues & mask));
        }
        if (activityTypes != null) activityTypes[activityTypes.length - 1] = type;
        // Signing identity permits a future send after a safe update. This invocation
        // carries only the exact creator generation validated above, including while
        // queued in another service after transport identity has been cleared.
        BooleanSupplier lifetime = () -> mPm.get(r.packageName) == creator
                && !mPm.isRemovalPending(r.packageName);
        Runnable beforeDispatch = mBeforeSendDispatch;
        if (beforeDispatch != null) beforeDispatch.run();
        if (!lifetime.getAsBoolean()) return ActivityManager.START_CANCELED;
        // Keep both option suppliers' authority across clearCallingIdentity. A
        // holder's options never inherit privileges from a system-created token.
        RuntimeException optionFailure = null;
        if (r.type == ActivityManager.INTENT_SENDER_ACTIVITY) {
            try {
                ActivityTaskManagerService.checkLaunchTaskOptions(r.activityOptions, mPm,
                        r.packageName, r.activityOptionsFromSystem);
                boolean system = mCallers.isSystem();
                ActivityTaskManagerService.checkLaunchTaskOptions(options, mPm,
                        system ? null : mCallers.callerPackage(), system);
            } catch (RuntimeException failure) { optionFailure = failure; }
        }
        SystemServer.log("send " + r);
        long ident = Binder.clearCallingIdentity();
        try {
            int result;
            switch (r.type) {
                case ActivityManager.INTENT_SENDER_BROADCAST:
                    // The acknowledged queue owns completion, including an empty
                    // receiver set. One-shot retirement does not revoke this send.
                    return mAm.sendBroadcastFor(r.packageName, intent, type, requiredPermission,
                            lifetime, code, finishedReceiver);
                case ActivityManager.INTENT_SENDER_ACTIVITY:
                    // PendingIntentRecord.sendInner isolates activity-start runtime
                    // failures from the token holder. Permission checks still run
                    // under creator authority and must publish no rejected target.
                    result = ActivityManager.START_SUCCESS;
                    try {
                        if (optionFailure != null) throw optionFailure;
                        result = activityLaunch != null
                                ? activityLaunch.start(r.packageName, activityIntents, activityTypes,
                                        lifetime, shareIdentity, launchOptions)
                                : mAm.startActivitiesFor(r.packageName, activityIntents, activityTypes,
                                        lifetime, shareIdentity, launchOptions);
                    } catch (RuntimeException failure) {
                        SystemServer.log("Unable to send startActivity intent: " + failure);
                    }
                    break;
                case ActivityManager.INTENT_SENDER_SERVICE:
                case ActivityManager.INTENT_SENDER_FOREGROUND_SERVICE:
                    mAm.startServiceFor(r.packageName, intent, type,
                            r.type == ActivityManager.INTENT_SENDER_FOREGROUND_SERVICE, lifetime);
                    result = lifetime.getAsBoolean() ? 0 : ActivityManager.START_CANCELED;
                    break;
                default:
                    result = 0;
            }
            if (finishedReceiver != null && result != ActivityManager.START_CANCELED) {
                try { finishedReceiver.performReceive(new Intent(intent), 0, null, null, false, false, 0); }
                catch (RemoteException | RuntimeException failed) {
                    SystemServer.log("PendingIntent completion listener unavailable: "
                            + failed.getClass().getSimpleName());
                }
            }
            return result;
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static boolean sharesIdentity(Bundle options) {
        return options != null && android.app.ActivityOptions.fromBundle(options).isShareIdentityEnabled();
    }

    private String codeIdentity(ApkPackage pkg) {
        synchronized (mCodeIdentities) {
            String cached = mCodeIdentities.get(pkg);
            if (cached != null) return cached;
            try {
                java.security.MessageDigest digest = java.security.MessageDigest.getInstance("SHA-256");
                android.content.pm.Signature[] signers = pkg.verifiedSignatures();
                if (signers != null) {
                    for (android.content.pm.Signature signer : signers) {
                        byte[] bytes = signer.toByteArray();
                        digest.update(java.nio.ByteBuffer.allocate(4).putInt(bytes.length).array());
                        digest.update(bytes);
                    }
                } else {
                    java.util.List<java.io.File> files = new java.util.ArrayList<>();
                    files.add(new java.io.File(pkg.apkPath));
                    android.content.pm.ApplicationInfo info = pkg.applicationInfo(0);
                    if (info.splitSourceDirs != null) for (String split : info.splitSourceDirs) {
                        files.add(new java.io.File(split));
                    }
                    files.sort(java.util.Comparator.comparing(java.io.File::getName));
                    byte[] buffer = new byte[32768];
                    for (java.io.File file : files) {
                        byte[] name = file.getName().getBytes(java.nio.charset.StandardCharsets.UTF_8);
                        digest.update(java.nio.ByteBuffer.allocate(4).putInt(name.length).array());
                        digest.update(name);
                        digest.update(java.nio.ByteBuffer.allocate(8).putLong(file.length()).array());
                        try (java.io.FileInputStream input = new java.io.FileInputStream(file)) {
                            for (int n; (n = input.read(buffer)) != -1;) digest.update(buffer, 0, n);
                        }
                    }
                }
                StringBuilder hex = new StringBuilder(signers == null ? "apk:" : "cert:");
                for (byte b : digest.digest()) {
                    hex.append(Character.forDigit((b >>> 4) & 15, 16));
                    hex.append(Character.forDigit(b & 15, 16));
                }
                String identity = hex.toString(); mCodeIdentities.put(pkg, identity); return identity;
            } catch (Exception e) { throw new SecurityException("Cannot identify PendingIntent creator code", e); }
        }
    }

    static String typeName(int type) {
        switch (type) {
            case ActivityManager.INTENT_SENDER_BROADCAST: return "broadcast";
            case ActivityManager.INTENT_SENDER_ACTIVITY: return "activity";
            case ActivityManager.INTENT_SENDER_ACTIVITY_RESULT: return "activity result";
            case ActivityManager.INTENT_SENDER_SERVICE: return "service";
            case ActivityManager.INTENT_SENDER_FOREGROUND_SERVICE: return "foreground service";
            default: return "type " + type;
        }
    }
}
