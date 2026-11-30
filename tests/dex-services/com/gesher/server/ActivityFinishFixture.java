/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.app.Activity;
import android.app.ActivityClient;
import android.app.ActivityManager;
import android.app.AppOpsManager;
import android.app.IActivityClientController;
import android.app.IActivityManager;
import android.app.IApplicationThread;
import android.app.Instrumentation;
import android.app.PendingIntent;
import android.app.ResultInfo;
import android.app.usage.IUsageStatsManager;
import android.app.usage.UsageEvents;
import android.app.usage.UsageEventsQuery;
import android.app.usage.UsageStats;
import android.app.usage.UsageStatsManager;
import android.app.servertransaction.ActivityResultItem;
import android.app.servertransaction.ActivityTransactionItem;
import android.app.servertransaction.ClientTransaction;
import android.app.servertransaction.ClientTransactionItem;
import android.app.servertransaction.DestroyActivityItem;
import android.app.servertransaction.LaunchActivityItem;
import android.app.servertransaction.PauseActivityItem;
import android.app.servertransaction.ResumeActivityItem;
import android.app.servertransaction.StopActivityItem;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.IIntentSender;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PermissionInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Parcel;
import android.os.RemoteException;
import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedActivityImpl;
import com.android.internal.pm.pkg.component.ParsedProviderImpl;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;
import java.util.function.Predicate;
import java.util.function.LongSupplier;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;
import sun.misc.Unsafe;

/** Exercises production finish selection and lifecycle using real framework transaction objects. */
public final class ActivityFinishFixture {
    private static final String OWNER = "fixture.finish.owner";
    private static final int PID = 884231, UID = 12621;
    private static final Unsafe UNSAFE;
    private static boolean binder;
    private static int checks;
    static {
        try {
            Field field = Unsafe.class.getDeclaredField("theUnsafe"); field.setAccessible(true);
            UNSAFE = (Unsafe) field.get(null);
        } catch (ReflectiveOperationException failure) { throw new ExceptionInInitializerError(failure); }
    }
    private interface Operation { void run() throws Exception; }
    private static void check(boolean okay, String reason) {
        if (!okay) throw new AssertionError(reason);
        checks++;
    }
    private static Field field(Class<?> type, String name) throws Exception {
        Field result = type.getDeclaredField(name); result.setAccessible(true); return result;
    }
    private static Object get(Object target, String name) throws Exception {
        return field(target.getClass(), name).get(target);
    }
    private static void set(Object target, String name, Object value) throws Exception {
        field(target.getClass(), name).set(target, value);
    }
    private static Class<?> type(String name) throws Exception {
        return Class.forName("com.gesher.server." + name);
    }
    private static Object construct(Class<?> type, Class<?>[] parameters, Object... arguments) throws Exception {
        Constructor<?> constructor = type.getDeclaredConstructor(parameters); constructor.setAccessible(true);
        try { return constructor.newInstance(arguments); }
        catch (InvocationTargetException failure) { return rethrow(failure.getCause()); }
    }
    private static Object rethrow(Throwable failure) throws Exception {
        if (failure instanceof Error error) throw error;
        if (failure instanceof Exception exception) throw exception;
        throw new AssertionError(failure);
    }
    @SuppressWarnings({"unchecked", "rawtypes"})
    private static Object state(String name) throws Exception {
        return Enum.valueOf((Class) type("ActivityTaskManagerService$State"), name);
    }
    private static IBinder token(Object record) throws Exception { return (IBinder) get(record, "token"); }
    private static Activity activity(Object record) throws Exception {
        Activity activity = (Activity) UNSAFE.allocateInstance(Activity.class);
        field(Activity.class, "mToken").set(activity, token(record));
        return activity;
    }
    private static ApkPackage code(String packageName) throws Exception {
        return code(packageName, null);
    }
    private static ApkPackage code(String packageName, String sharedUserId) throws Exception {
        return code(packageName, sharedUserId, UID, null);
    }
    private static ApkPackage code(String packageName, String sharedUserId, int uid, String authority)
            throws Exception {
        return code(packageName, sharedUserId, uid, authority, false);
    }
    private static ApkPackage code(String packageName, String sharedUserId, int uid, String authority,
            boolean exported) throws Exception {
        return code(packageName, sharedUserId, uid, authority, exported, ActivityInfo.CONTENT_URI_PERMISSION_NONE);
    }
    private static ApkPackage code(String packageName, String sharedUserId, int uid, String authority,
            boolean exported, int requiredCallerUriPermission) throws Exception {
        PackageImpl parsed = (PackageImpl) PackageImpl.forTesting(packageName, "/fixture/finish/base.apk");
        parsed.setEnabled(true); parsed.setTargetSdkVersion(36);
        if (sharedUserId != null) parsed.setSharedUserId(sharedUserId);
        parsed.addUsesPermission(new com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl(
                android.Manifest.permission.PACKAGE_USAGE_STATS, 0, java.util.Set.of()));
        // These records represent admitted activities; their synthetic package must
        // declare them when asynchronous admission rechecks installed enabled state.
        for (String name : List.of("Above", "Bottom", "Caller", "Child", "Last", "Match1", "Match2",
                "Middle", "NotChild", "Other", "OtherCode", "OtherParent", "OtherTask", "OtherWho",
                "Parent", "Pending", "Receiver", "Resuming", "Root", "RootWithResult", "Sibling", "Top")) {
            ParsedActivityImpl activity = new ParsedActivityImpl();
            activity.setPackageName(packageName); activity.setName(packageName + "." + name); activity.setEnabled(true);
            activity.setExported(exported);
            activity.setRequireContentUriPermissionFromCaller(requiredCallerUriPermission);
            parsed.addActivity(activity);
        }
        if (authority != null) {
            ParsedProviderImpl provider = new ParsedProviderImpl();
            provider.setPackageName(packageName);
            provider.setName(packageName + ".Provider");
            provider.setEnabled(true);
            provider.setAuthority(authority);
            provider.setGrantUriPermissions(true);
            parsed.addProvider(provider);
        }
        parsed.hideAsFinal();
        ApkPackage code = (ApkPackage) UNSAFE.allocateInstance(ApkPackage.class);
        set(code, "packageName", packageName); set(code, "parsed", parsed); set(code, "mUid", uid);
        set(code, "apkPath", "/fixture/finish/base.apk"); set(code, "mDataDir", "/fixture/finish/data");
        set(code, "sharedLibraries", field(SharedLibraryGraph.class, "EMPTY").get(null));
        set(code, "mSigningIdentityChecked", true);
        set(code, "mVerifiedSignatures", new Signature[]{new Signature(new byte[]{1})});
        return code;
    }
    private static final class Event {
        final IBinder token;
        final ClientTransactionItem item;
        Event(IBinder token, ClientTransactionItem item) { this.token = token; this.item = item; }
    }
    private static final class AppThread extends IApplicationThread.Default {
        final IBinder binder = new Binder();
        final List<Event> events = new ArrayList<>();
        final ArrayDeque<Event> pending = new ArrayDeque<>();
        IActivityClientController controller;
        boolean autoAck = true;
        boolean rejectNextResult;
        Operation beforeTransaction;
        Operation onRejectedResult;
        int exits;
        @Override public IBinder asBinder() { return binder; }
        @Override public void scheduleExit() { exits++; }
        @Override public void scheduleTransaction(ClientTransaction transaction) throws RemoteException {
            if (rejectNextResult && transaction.getTransactionItems().stream()
                    .anyMatch(ActivityResultItem.class::isInstance)) {
                rejectNextResult = false;
                try { if (onRejectedResult != null) onRejectedResult.run(); }
                catch (Exception failure) { throw new AssertionError("Failed transaction fixture failed", failure); }
                throw new RemoteException("Fixture recipient disconnected before result delivery");
            }
            try {
                if (beforeTransaction != null) beforeTransaction.run();
                for (ClientTransactionItem item : transaction.getTransactionItems()) {
                    Event event = new Event(item instanceof ActivityTransactionItem activity
                            ? activity.getActivityToken() : item instanceof LaunchActivityItem launch
                                    ? launch.getActivityToken() : null, item);
                    events.add(event);
                    if (autoAck) acknowledge(event); else pending.addLast(event);
                }
            } catch (Exception failure) { throw new AssertionError("Lifecycle callback failed", failure); }
        }
        void acknowledge(Event event) throws Exception {
            if (event.item instanceof PauseActivityItem) controller.activityPaused(event.token);
            else if (event.item instanceof StopActivityItem)
                controller.activityStopped(event.token, null, null, null, null);
            else if (event.item instanceof DestroyActivityItem) controller.activityDestroyed(event.token);
            else if (event.item instanceof ResumeActivityItem) controller.activityResumed(event.token, false);
        }
        void drain() throws Exception {
            int remaining = 100;
            while (!pending.isEmpty()) {
                check(--remaining > 0, "Lifecycle did not settle"); acknowledge(pending.removeFirst());
            }
        }
        int count(Object record, Class<?> itemType) throws Exception {
            int count = 0;
            for (Event event : events) if (event.token == token(record) && itemType.isInstance(event.item)) count++;
            return count;
        }
        @SuppressWarnings("unchecked")
        List<ResultInfo> results(Object record) throws Exception {
            List<ResultInfo> results = new ArrayList<>();
            for (Event event : events) if (event.token == token(record) && event.item instanceof ActivityResultItem)
                results.addAll((List<ResultInfo>) field(ActivityResultItem.class, "mResultInfoList").get(event.item));
            return results;
        }
    }
    private static final class Harness {
        final Class<?> atmType = type("ActivityTaskManagerService");
        final Class<?> recordType = type("ActivityTaskManagerService$ActivityRecord");
        final Class<?> processType = type("ActivityTaskManagerService$ProcessRecord");
        final PackageManagerService pm;
        final Object atm, process;
        final ApkPackage apk;
        final List<Object> records;
        final AppThread thread = new AppThread();
        final IActivityClientController controller;
        Harness() throws Exception { this((String) null); }
        Harness(String sharedUserId, ApkPackage... peers) throws Exception {
            this(code(OWNER, sharedUserId), peers);
        }
        @SuppressWarnings("unchecked")
        Harness(ApkPackage owner, ApkPackage... peers) throws Exception {
            apk = owner;
            List<ApkPackage> installed = new ArrayList<>(List.of(apk));
            installed.addAll(List.of(peers));
            pm = new PackageManagerService(installed);
            atm = construct(atmType, new Class<?>[]{PackageManagerService.class}, pm);
            construct(type("ActivityManagerService"), new Class<?>[]{atmType,
                    PackageManagerService.class, type("NotificationManagerService")}, atm, pm, null);
            long original = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long) UID << 32) | PID);
                process = construct(processType, new Class<?>[]{atmType, int.class, IApplicationThread.class}, atm, PID, thread);
            } finally { Binder.restoreCallingIdentity(original); }
            set(process, "packageName", OWNER); set(process, "processName", OWNER); set(process, "ready", true);
            ((List<Object>) get(atm, "mProcesses")).add(process);
            records = (List<Object>) get(atm, "mActivities");
            IActivityClientController implementation = (IActivityClientController) get(atm, "mClientImpl");
            if (binder) {
                StandIn.setStrict(true);
                IBinder target = StandIn.of(IActivityClientController.class, implementation).asBinder();
                controller = IActivityClientController.Stub.asInterface(new Binder() {
                    @Override public IInterface queryLocalInterface(String descriptor) { return null; }
                    @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                            throws RemoteException { return target.transact(code, data, reply, flags); }
                });
            } else controller = implementation;
            thread.controller = controller;
            ActivityClient.setActivityClientController(controller);
        }
        Object record(String name, int task, String affinity, String state) throws Exception {
            return record(name, task, affinity, state, null, null, -1);
        }
        Object record(String name, int task, String affinity, String state,
                Object parent, String resultWho, int request) throws Exception {
            return record(apk, process, name, task, affinity, state, parent, resultWho, request);
        }
        @SuppressWarnings("unchecked")
        Object record(ApkPackage target, Object app, String name, int task, String affinity, String state,
                Object parent, String resultWho, int request) throws Exception {
            ActivityInfo info = new ActivityInfo();
            info.packageName = target.packageName; info.name = target.packageName + "." + name;
            info.applicationInfo = target.applicationInfo(0); info.taskAffinity = affinity;
            info.screenOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
            Object record = construct(recordType, new Class<?>[]{atmType, ActivityInfo.class, Intent.class,
                    int.class, int.class, String.class, recordType, String.class, int.class},
                    atm, info, new Intent(), task, PID, OWNER, parent, resultWho, request);
            set(record, "app", app); set(record, "state", state(state));
            records.add(record);
            if (app != null) ((List<Object>) get(app, "activities")).add(record);
            List<Integer> order = (List<Integer>) get(atm, "mTaskOrder");
            if (!order.contains(task)) order.add(task);
            return record;
        }
        void asApp(Operation action) throws Exception {
            long original = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long) UID << 32) | PID);
                check(Binder.getCallingUid() == UID && Binder.getCallingPid() == PID, "Caller identity unavailable");
                action.run();
            } finally { Binder.restoreCallingIdentity(original); }
        }
        void gone(Object... selected) throws Exception {
            for (Object record : selected) {
                check(!records.contains(record) && get(record, "state") == state("DESTROYED"),
                        "Selected activity survived: " + ((ActivityInfo) get(record, "info")).name);
                check(thread.count(record, ResumeActivityItem.class) == 0,
                        "Activity selected for finish was resumed");
            }
        }
        void alive(Object... selected) throws Exception {
            for (Object record : selected) check(records.contains(record) && !(boolean) get(record, "finishing"),
                    "Unselected activity was finished");
        }
    }

    private static void removeTask() throws Exception {
        Harness h = new Harness();
        Object root = h.record("Root", 1, "a", "STOPPED");
        Object unrelated = h.record("OtherTask", 2, "a", "RESUMED");
        Object top = h.record("Top", 1, "a", "RESUMED");
        Object pending = h.record("Pending", 1, "a", "INITIALIZING");
        set(pending, "waitingFor", top);
        h.thread.beforeTransaction = () -> {
            for (Object record : List.of(root, top, pending))
                check((boolean) get(record, "finishing"), "Group was not marked before callback reentry");
        };
        Activity activity = activity(root);
        h.asApp(activity::finishAndRemoveTask);
        check(activity.isFinishing(), "Public root finishAndRemoveTask did not finish its Activity");
        h.gone(root, top, pending); h.alive(unrelated);
        check(h.thread.count(top, PauseActivityItem.class) == 1
                        && h.thread.count(top, StopActivityItem.class) == 1
                        && h.thread.count(top, DestroyActivityItem.class) == 1,
                "Resumed task member did not traverse pause, stop, destroy exactly once");
        check(h.thread.count(pending, DestroyActivityItem.class) == 0,
                "An unlaunched activity received a destroy transaction");

        Harness reentry = new Harness();
        Object resuming = reentry.record("Resuming", 4, "a", "RESUMING");
        Object last = reentry.record("Last", 4, "a", "STOPPED");
        set(last, "accountCompletion", (Runnable) () -> {
            try {
                check((boolean) get(resuming, "finishing"), "Completion ran before the group was marked");
                reentry.controller.activityResumed(token(resuming), false);
            } catch (Exception failure) { throw new AssertionError(failure); }
        });
        reentry.asApp(() -> activity(resuming).finishAndRemoveTask());
        reentry.gone(resuming, last);
        check(reentry.thread.count(resuming, PauseActivityItem.class) == 1,
                "A reentrant resume acknowledgement stranded a finishing activity");

        for (int flag : new int[]{Activity.DONT_FINISH_TASK_WITH_ACTIVITY,
                Activity.FINISH_TASK_WITH_ROOT_ACTIVITY, Activity.FINISH_TASK_WITH_ACTIVITY}) {
            Harness f = new Harness();
            Object bottom = f.record("Bottom", 11, "a", "RESUMED");
            Object caller = f.record("Caller", 11, "a", "STOPPED");
            Object other = f.record("Other", 12, "a", "RESUMED");
            f.asApp(() -> {
                if (flag == Activity.FINISH_TASK_WITH_ROOT_ACTIVITY) activity(caller).finishAndRemoveTask();
                else check(f.controller.finishActivity(token(caller), Activity.RESULT_CANCELED, null, flag),
                        "Finish rejected a live activity");
            });
            f.gone(caller); f.alive(other);
            if (flag == Activity.FINISH_TASK_WITH_ACTIVITY) f.gone(bottom); else f.alive(bottom);
        }
        // Task removal cancels any outstanding result, even if the finishing
        // activity supplied RESULT_OK/data. An ordinary finish retains them.
        for (int flag : new int[]{Activity.DONT_FINISH_TASK_WITH_ACTIVITY,
                Activity.FINISH_TASK_WITH_ROOT_ACTIVITY, Activity.FINISH_TASK_WITH_ACTIVITY}) {
            Harness f = new Harness();
            Object receiver = f.record("Receiver", 15, "b", "STOPPED");
            Object source = f.record("RootWithResult", 16, "a", "STOPPED", receiver, "result", 15);
            Object sibling = f.record("Sibling", 16, "a", "STOPPED");
            Intent data = new Intent("fixture.finish.result");
            f.asApp(() -> check(f.controller.finishActivity(token(source), Activity.RESULT_OK, data, flag),
                    "Result-bearing finish was rejected"));
            List<?> pendingResults = (List<?>) get(receiver, "pendingResults");
            check(pendingResults.size() == 1, "Finish did not complete the outstanding result");
            ResultInfo result = (ResultInfo) pendingResults.get(0);
            if (flag == Activity.DONT_FINISH_TASK_WITH_ACTIVITY) {
                check(result.mResultCode == Activity.RESULT_OK && result.mData != null
                                && data.getAction().equals(result.mData.getAction()),
                        "Ordinary activity finish lost its supplied result");
                f.alive(sibling);
            } else {
                check(result.mResultCode == Activity.RESULT_CANCELED && result.mData == null,
                        "Task removal forwarded a supplied result instead of canceling it");
                f.gone(sibling);
            }
            f.gone(source); f.alive(receiver);
        }
        System.out.println("Activity finish: root-only flag 1, unconditional flag 2, ordinary flag 0, interleaved tasks and unlaunched member passed");
    }

    private static void activityResultUriGrants() throws Exception {
        String authority = OWNER + ".files";
        Uri data = Uri.parse("content://" + authority + "/data");
        Uri item = Uri.parse("content://" + authority + "/clip");
        Uri nested = Uri.parse("content://" + authority + "/nested");
        Uri unflaggedUri = Uri.parse("content://" + authority + "/unflagged");
        Uri privateUri = Uri.parse("content://fixture.finish.other.files/private");
        int read = Intent.FLAG_GRANT_READ_URI_PERMISSION;
        int write = Intent.FLAG_GRANT_WRITE_URI_PERMISSION;
        ApkPackage recipient = code("fixture.finish.recipient", null, UID + 1, null);
        ApkPackage other = code("fixture.finish.other", null, UID + 2, privateUri.getAuthority());
        Harness h = new Harness(code(OWNER, null, UID, authority), recipient, other);
        var uriGrants = h.atmType.getDeclaredMethod("uriGrants");
        uriGrants.setAccessible(true);
        UriGrants grants = (UriGrants) uriGrants.invoke(h.atm);
        Object first = h.record(recipient, null, "Receiver", 71, "receiver", "STOPPED", null, null, -1);
        Object second = h.record(recipient, null, "Receiver", 72, "receiver", "STOPPED", null, null, -1);
        Object up = h.record("Parent", 75, "up", "STOPPED");
        Object source = h.record("Caller", 73, "sender", "STOPPED", first, "finish", 41);
        check(!grants.canAccess(recipient, data, read, 0), "Private provider was accessible before finish");

        Intent invalid = new Intent().setData(data).addFlags(read);
        invalid.setClipData(ClipData.newRawUri("inaccessible", privateUri));
        h.asApp(() -> {
            try {
                h.controller.finishActivity(token(source), Activity.RESULT_OK, invalid, 0);
                throw new AssertionError("Finish accepted an inaccessible ClipData URI");
            } catch (SecurityException expected) {
                h.alive(source);
            }
        });
        check(((List<?>) get(first, "pendingResults")).isEmpty()
                        && !grants.canAccess(recipient, data, read, 0),
                "Rejected result published a partial batch or result");

        Intent result = new Intent().setData(data).addFlags(read);
        ClipData clips = ClipData.newRawUri("item", item);
        clips.addItem(new ClipData.Item(new Intent().setData(nested).addFlags(write)));
        result.setClipData(clips);
        h.asApp(() -> check(h.controller.finishActivity(token(source), Activity.RESULT_OK, result, 0),
                "Authorized provider could not finish with a URI result"));
        h.gone(source);
        List<?> results = (List<?>) get(first, "pendingResults");
        check(results.size() == 1 && ((ResultInfo) results.get(0)).mRequestCode == 41
                        && data.equals(((ResultInfo) results.get(0)).mData.getData()),
                "Stopped recipient lost its actual pending result");
        for (Uri uri : List.of(data, item, nested)) {
            check(grants.canAccess(recipient, uri, read, 0), "Result did not grant read access to " + uri);
            check(!grants.canAccess(recipient, uri, write, 0), "Result granted an unrequested write mode to " + uri);
            check(!grants.canAccess(other, uri, read, 0), "Result granted access to an unrelated app");
        }

        Object unflagged = h.record("Child", 74, "sender", "STOPPED", second, null, 42);
        h.asApp(() -> check(h.controller.finishActivity(token(unflagged), Activity.RESULT_OK,
                new Intent().setData(unflaggedUri), 0), "Unflagged content result failed"));
        check(!grants.canAccess(recipient, unflaggedUri, read, 0),
                "URI result without grant flags conveyed a permission");

        Object navigate = h.record("Top", 75, "up", "STOPPED", second, null, 43);
        Intent destination = new Intent().setClassName(OWNER, OWNER + ".Parent");
        h.asApp(() -> check(h.controller.navigateUpTo(token(navigate), destination, null,
                Activity.RESULT_OK, new Intent().setData(item).addFlags(read)),
                "Authorized Up-navigation result failed"));
        h.gone(navigate); h.alive(up);

        long old = Binder.clearCallingIdentity();
        try {
            check(h.controller.finishActivity(token(first), Activity.RESULT_CANCELED, null, 0),
                    "Could not remove first recipient record");
            check(!grants.canAccess(recipient, data, read, 0) && !grants.canAccess(recipient, nested, read, 0),
                    "URI grants outlived the receiving Activity record");
            check(grants.canAccess(recipient, item, read, 0), "Retiring one owner revoked the other owner's grant");
            check(h.controller.finishActivity(token(second), Activity.RESULT_CANCELED, null, 0),
                    "Could not remove second recipient record");
            check(!grants.canAccess(recipient, item, read, 0), "Up result grant outlived the second recipient");
        } finally { Binder.restoreCallingIdentity(old); }
        System.out.println("Activity finish URI grants passed: result data, ClipData, delegation and recipient lifetime");
    }

    /**
     * A result carrying URI grants publishes them under the package manager's monitor while
     * an activity start holds that monitor and asks this service for the caller's process.
     * Both orders used to be possible (ATMS -> mPm on finish, mPm -> ATMS on start).
     */
    private static void resultGrantLockOrder() throws Exception {
        String authority = OWNER + ".files";
        Uri data = Uri.parse("content://" + authority + "/concurrent");
        int read = Intent.FLAG_GRANT_READ_URI_PERMISSION;
        ApkPackage recipient = code("fixture.finish.recipient", null, UID + 1, null);
        Harness h = new Harness(code(OWNER, null, UID, authority), recipient);
        var uriGrants = h.atmType.getDeclaredMethod("uriGrants");
        uriGrants.setAccessible(true);
        UriGrants grants = (UriGrants) uriGrants.invoke(h.atm);
        Object receiver = h.record(recipient, null, "Receiver", 81, "receiver", "STOPPED", null, null, -1);
        // Keeps the caller's process attached between rounds: a process with no activity
        // left is told to exit and could no longer finish one.
        h.record("Parent", 80, "anchor", "STOPPED");
        ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
        Intent parent = new Intent().setClassName(OWNER, OWNER + ".Parent").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        int rounds = 150;
        for (int i = 0; i < rounds; i++) {
            Object source = h.record("Caller", 82, "sender", "STOPPED", receiver, "concurrent", i);
            java.util.concurrent.CountDownLatch go = new java.util.concurrent.CountDownLatch(1);
            Throwable[] failures = new Throwable[2];
            boolean[] finished = new boolean[1];
            Thread finisher = new Thread(() -> {
                try {
                    go.await();
                    h.asApp(() -> finished[0] = h.controller.finishActivity(token(source), Activity.RESULT_OK,
                            new Intent().setData(data).addFlags(read), 0));
                } catch (Throwable failure) { failures[0] = failure; }
            }, "fixture-result-finish");
            Thread starter = new Thread(() -> {
                try {
                    go.await();
                    h.asApp(() -> atm.startActivity(h.thread, OWNER, null, new Intent(parent), null, null,
                            null, -1, 0, null, null));
                } catch (Throwable failure) { failures[1] = failure; }
            }, "fixture-start");
            finisher.start();
            starter.start();
            go.countDown();
            finisher.join(10_000);
            starter.join(10_000);
            if (finisher.isAlive() || starter.isAlive()) {
                throw new AssertionError("Activity start and result finish deadlocked in round " + i);
            }
            if (failures[0] != null) throw new AssertionError("Result finish failed in round " + i, failures[0]);
            if (failures[1] != null) throw new AssertionError("Activity start failed in round " + i, failures[1]);
            if (!finished[0]) throw new AssertionError("Result finish was refused in round " + i);
        }
        check(((List<?>) get(receiver, "pendingResults")).size() == rounds
                        && grants.canAccess(recipient, data, read, 0),
                "Concurrent finishes lost a result or its URI grant");
        long old = Binder.clearCallingIdentity();
        try {
            check(h.controller.finishActivity(token(receiver), Activity.RESULT_CANCELED, null, 0),
                    "Could not remove the recipient record");
        } finally { Binder.restoreCallingIdentity(old); }
        check(!grants.canAccess(recipient, data, read, 0), "Result grants outlived the receiving record");
        System.out.println("Activity finish URI grants and concurrent starts passed: " + rounds + " rounds");
    }

    /**
     * A start's intent URI grants are published before the activity monitor (lock order: mPm,
     * then the monitor). Once the start passes its pre-publication point, a thread holding mPm
     * takes the monitor while the starter waits for mPm: a publish under the monitor deadlocks.
     */
    private static void startGrantLockOrder() throws Exception {
        String authority = OWNER + ".files";
        Uri data = Uri.parse("content://" + authority + "/started");
        int read = Intent.FLAG_GRANT_READ_URI_PERMISSION;
        String recipientName = "fixture.finish.recipient";
        ApkPackage recipient = code(recipientName, null, UID + 1, null, true);
        Harness h = new Harness(code(OWNER, null, UID, authority), recipient);
        var uriGrants = h.atmType.getDeclaredMethod("uriGrants");
        uriGrants.setAccessible(true);
        UriGrants grants = (UriGrants) uriGrants.invoke(h.atm);
        h.record("Parent", 80, "anchor", "STOPPED");
        ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
        java.util.concurrent.CountDownLatch passed = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch holding = new java.util.concurrent.CountDownLatch(1);
        field(h.atmType, "mBeforeActivityPublication").set(h.atm, (Runnable) () -> {
            passed.countDown();
            try {
                check(holding.await(5, java.util.concurrent.TimeUnit.SECONDS), "The mPm holder did not start");
            } catch (InterruptedException e) { throw new AssertionError(e); }
        });
        int[] result = {Integer.MIN_VALUE};
        Throwable[] failure = new Throwable[1];
        Intent launch = new Intent().setClassName(recipientName, recipientName + ".Receiver").setData(data)
                .addFlags(read | Intent.FLAG_ACTIVITY_NEW_TASK);
        Thread starter = new Thread(() -> {
            try {
                h.asApp(() -> result[0] = atm.startActivity(h.thread, OWNER, null, launch, null, null,
                        null, -1, 0, null, null));
            } catch (Throwable t) { failure[0] = t; }
        }, "fixture-granting-start");
        boolean[] tookMonitor = new boolean[1];
        Thread holder = new Thread(() -> {
            try { passed.await(); } catch (InterruptedException e) { return; }
            synchronized (h.pm) {
                holding.countDown();
                long until = System.nanoTime() + 5_000_000_000L;
                while (starter.isAlive() && starter.getState() != Thread.State.BLOCKED
                        && System.nanoTime() < until) Thread.yield();
                synchronized (h.atm) { tookMonitor[0] = true; }
            }
        }, "fixture-mpm-holder");
        holder.setDaemon(true);
        starter.setDaemon(true);
        holder.start();
        starter.start();
        holder.join(15_000);
        starter.join(15_000);
        field(h.atmType, "mBeforeActivityPublication").set(h.atm, null);
        if (holder.isAlive() || starter.isAlive()) {
            throw new AssertionError("A start published its URI grants under the activity monitor (deadlock)");
        }
        if (failure[0] != null) throw new AssertionError("The granting start failed", failure[0]);
        check(tookMonitor[0] && result[0] == ActivityManager.START_SUCCESS,
                "The granting start did not succeed: " + result[0]);
        Object started = null;
        for (Object record : h.records) {
            if (((ActivityInfo) get(record, "info")).packageName.equals(recipientName)) started = record;
        }
        check(started != null && grants.canAccess(recipient, data, read, 0)
                        && ((java.util.Map<?, ?>) get(grants, "mOwned")).containsKey(token(started))
                        && ((java.util.Map<?, ?>) get(grants, "mOwned")).size() == 1,
                "The started record does not own its intent's URI grant");
        long old = Binder.clearCallingIdentity();
        try {
            check(h.controller.finishActivity(token(started), Activity.RESULT_CANCELED, null, 0),
                    "Could not remove the started record");
        } finally { Binder.restoreCallingIdentity(old); }
        check(!grants.canAccess(recipient, data, read, 0), "Start grants outlived the started record");
        System.out.println("Activity start URI grants published before the activity monitor passed");
    }

    /**
     * android:requireContentUriPermissionFromCaller: the start is refused unless the caller
     * itself holds the declared access to every content URI of the Intent (data, ClipData,
     * ClipData Intents and EXTRA_STREAM), with or without grant flags. A URI grant the
     * caller holds satisfies it until its owner ends; a refused start creates no record
     * and publishes none of its grants.
     */
    private static Intent withClip(Intent intent, ClipData clip) { intent.setClipData(clip); return intent; }
    private static List<Object> snapshot(Harness h) {
        synchronized (h.atm) { return new ArrayList<>(h.records); }
    }
    /** Records can only leave (an abandoned process launch), never join, after a refusal. */
    private static boolean noneAdded(Harness h, List<Object> before) {
        synchronized (h.atm) {
            for (Object record : h.records) if (!before.contains(record)) return false;
            return true;
        }
    }

    private static void requiredCallerContentUriPermission() throws Exception {
        String authority = OWNER + ".files";
        Uri own = Uri.parse("content://" + authority + "/own");
        Uri privateUri = Uri.parse("content://fixture.finish.other.files/private");
        int read = Intent.FLAG_GRANT_READ_URI_PERMISSION;
        int[] modes = {ActivityInfo.CONTENT_URI_PERMISSION_READ, ActivityInfo.CONTENT_URI_PERMISSION_WRITE,
                ActivityInfo.CONTENT_URI_PERMISSION_READ_OR_WRITE, ActivityInfo.CONTENT_URI_PERMISSION_READ_AND_WRITE};
        // With only a read grant: read and read-or-write are met, write and read-and-write are not.
        boolean[] metByRead = {true, false, true, false};
        List<ApkPackage> peers = new ArrayList<>();
        for (int i = 0; i < modes.length; i++) {
            peers.add(code("fixture.finish.required" + i, null, UID + 10 + i, null, true, modes[i]));
        }
        ApkPackage plain = code("fixture.finish.plain", null, UID + 1, null, true);
        ApkPackage other = code("fixture.finish.other", null, UID + 2, privateUri.getAuthority());
        peers.add(plain); peers.add(other);
        Harness h = new Harness(code(OWNER, null, UID, authority), peers.toArray(new ApkPackage[0]));
        var uriGrants = h.atmType.getDeclaredMethod("uriGrants");
        uriGrants.setAccessible(true);
        UriGrants grants = (UriGrants) uriGrants.invoke(h.atm);
        var prepare = UriGrants.class.getDeclaredMethod("prepareIntent", int.class, String.class, Intent.class);
        var publish = UriGrants.class.getDeclaredMethod("publish", IBinder.class, List.class);
        var revoke = UriGrants.class.getDeclaredMethod("revokeByOwner", IBinder.class);
        prepare.setAccessible(true); publish.setAccessible(true); revoke.setAccessible(true);
        h.record("Parent", 80, "anchor", "STOPPED");
        ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
        for (int i = 0; i < modes.length; i++) {
            check(peers.get(i).activityInfo(peers.get(i).packageName + ".Receiver", 0)
                            .requireContentUriPermissionFromCaller == modes[i],
                    "PackageManager lost requireContentUriPermissionFromCaller " + modes[i]);
        }
        for (int i = 0; i < modes.length; i++) {
            String name = peers.get(i).packageName;
            ApkPackage target = peers.get(i);
            int mode = modes[i];
            boolean met = metByRead[i];
            Intent base = new Intent().setClassName(name, name + ".Receiver").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            int[] result = {Integer.MIN_VALUE};
            h.asApp(() -> result[0] = atm.startActivity(h.thread, OWNER, null, new Intent(base).setData(own),
                    null, null, null, -1, 0, null, null));
            check(result[0] >= ActivityManager.START_SUCCESS, "The caller's own content URI was refused: " + result[0]);
            h.asApp(() -> result[0] = atm.startActivity(h.thread, OWNER, null,
                    new Intent(base).setData(Uri.parse("file:///fixture/not-content")), null, null, null, -1, 0, null, null));
            check(result[0] >= ActivityManager.START_SUCCESS, "A non-content URI was checked: " + result[0]);

            ClipData clip = ClipData.newRawUri("own", own);
            clip.addItem(new ClipData.Item(privateUri));
            ClipData nested = ClipData.newRawUri("own", own);
            nested.addItem(new ClipData.Item(new Intent().setData(privateUri)));
            List<Intent> carrying = List.of(
                    new Intent(base).setData(privateUri),
                    withClip(new Intent(base).setData(own).addFlags(read), clip),
                    withClip(new Intent(base), nested),
                    new Intent(base).putExtra(Intent.EXTRA_STREAM, privateUri),
                    new Intent(base).putParcelableArrayListExtra(Intent.EXTRA_STREAM,
                            new ArrayList<>(List.of(own, privateUri))));
            for (Intent denied : carrying) {
                List<Object> before = snapshot(h);
                h.asApp(() -> {
                    try {
                        atm.startActivity(h.thread, OWNER, null, new Intent(denied), null, null, null, -1, 0, null, null);
                        throw new AssertionError("Started without the caller's access to " + privateUri + ": " + denied);
                    } catch (SecurityException expected) {
                        check(expected.getMessage() != null && expected.getMessage().contains(privateUri.toString()),
                                "The refusal does not name the URI");
                    }
                });
                check(noneAdded(h, before) && !grants.canAccess(target, own, read, 0),
                        "A refused start created a record or published a grant");
            }

            // A URI grant the caller holds satisfies the requirement while it is owned.
            IBinder owner = new Binder("fixture caller grant");
            publish.invoke(grants, owner, prepare.invoke(grants, other.uid(), OWNER,
                    new Intent().setData(privateUri).addFlags(read)));
            check(grants.canAccess(h.apk, privateUri, read, 0), "The caller's URI grant was not published");
            for (Intent carried : carrying) {
                if (met) {
                    h.asApp(() -> result[0] = atm.startActivity(h.thread, OWNER, null, new Intent(carried),
                            null, null, null, -1, 0, null, null));
                    check(result[0] >= ActivityManager.START_SUCCESS,
                            "A held read grant did not satisfy " + mode + ": " + result[0]);
                } else {
                    h.asApp(() -> {
                        try {
                            atm.startActivity(h.thread, OWNER, null, new Intent(carried), null, null, null, -1, 0, null, null);
                            throw new AssertionError("A read grant satisfied the write requirement " + mode);
                        } catch (SecurityException expected) { checks++; }
                    });
                }
            }
            revoke.invoke(grants, owner);
            List<Object> before = snapshot(h);
            h.asApp(() -> {
                try {
                    atm.startActivity(h.thread, OWNER, null, new Intent(base).setData(privateUri),
                            null, null, null, -1, 0, null, null);
                    throw new AssertionError("A revoked caller grant still satisfied the requirement");
                } catch (SecurityException expected) { checks++; }
            });
            check(noneAdded(h, before), "A start after revocation created a record");
        }
        // Without the attribute the caller's access is not required unless it grants.
        int[] plainResult = {Integer.MIN_VALUE};
        h.asApp(() -> plainResult[0] = atm.startActivity(h.thread, OWNER, null, new Intent()
                .setClassName(plain.packageName, plain.packageName + ".Receiver")
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK).setData(privateUri), null, null, null, -1, 0, null, null));
        check(plainResult[0] >= ActivityManager.START_SUCCESS && !grants.canAccess(plain, privateUri, read, 0),
                "An activity without the attribute refused an unflagged URI: " + plainResult[0]);
        System.out.println("Activity requireContentUriPermissionFromCaller passed: data, ClipData, nested Intent,"
                + " EXTRA_STREAM, held and revoked grants, four modes");
    }

    @SuppressWarnings("unchecked")
    private static void resumeResultRecovery() throws Exception {
        for (boolean replaceDuringFailure : List.of(false, true)) {
            Harness h = new Harness();
            int receiverTask = 76;
            Object receiver = h.record("Receiver", receiverTask, "receiver", "STOPPING");
            Object source = h.record("Child", 77, "sender", "STOPPED", receiver, "resume-result", 45);
            Bundle saved = new Bundle();
            saved.putString("state", "saved before the result");
            Intent data = new Intent("fixture.finish.resume");
            h.asApp(() -> {
                h.controller.activityStopped(token(receiver), saved, null, null, null);
                check(h.controller.finishActivity(token(source), Activity.RESULT_OK, data, 0),
                        "Could not queue result for stopped activity");
            });
            List<ResultInfo> pending = (List<ResultInfo>) get(receiver, "pendingResults");
            check(pending.size() == 1, "Expected one pending result before resume");
            ResultInfo expected = pending.get(0);
            ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
            AppThread replacement = new AppThread();
            replacement.autoAck = false;
            if (replaceDuringFailure) {
                h.thread.onRejectedResult = () -> {
                    long identity = Binder.clearCallingIdentity();
                    try {
                        var died = h.atmType.getDeclaredMethod("processDied", h.processType);
                        died.setAccessible(true);
                        died.invoke(h.atm, h.process);
                        Binder.restoreCallingIdentity(((long) UID << 32) | (PID + 1));
                        Object newProcess = construct(h.processType, new Class<?>[]{h.atmType, int.class,
                                IApplicationThread.class}, h.atm, PID + 1, replacement);
                        Binder.clearCallingIdentity();
                        set(newProcess, "packageName", OWNER);
                        set(newProcess, "processName", OWNER);
                        set(newProcess, "ready", true);
                        ((List<Object>) get(h.atm, "mProcesses")).add(newProcess);
                        replacement.controller = h.controller;
                        atm.moveTaskToFront(null, OWNER, receiverTask, 0, null);
                        check(replacement.count(receiver, LaunchActivityItem.class) == 0,
                                "Replacement launched before the in-flight result was settled");
                    } finally { Binder.restoreCallingIdentity(identity); }
                };
            }
            h.thread.rejectNextResult = true;
            h.asApp(() -> atm.moveTaskToFront(h.thread, OWNER, receiverTask, 0, null));
            check(h.thread.results(receiver).isEmpty(), "Rejected transaction delivered a result");
            if (replaceDuringFailure) {
                LaunchActivityItem launch = (LaunchActivityItem) replacement.events.stream()
                        .map(event -> event.item).filter(LaunchActivityItem.class::isInstance)
                        .findFirst().orElseThrow(() -> new AssertionError("Replacement launch was stranded"));
                List<ResultInfo> delivered = (List<ResultInfo>) field(LaunchActivityItem.class,
                        "mPendingResults").get(launch);
                Bundle restored = (Bundle) field(LaunchActivityItem.class, "mState").get(launch);
                check(List.of(expected).equals(delivered) && restored != null
                                && "saved before the result".equals(restored.getString("state")),
                        "Replacement launch lost the result or saved activity state");
                long identity = Binder.clearCallingIdentity();
                try {
                    Binder.restoreCallingIdentity(((long) UID << 32) | (PID + 1));
                    replacement.drain();
                } finally { Binder.restoreCallingIdentity(identity); }
                check(get(receiver, "state") == state("RESUMED"), "Replacement did not acknowledge resume");
            } else {
                check(get(receiver, "state") == state("STOPPED") && pending.equals(List.of(expected)),
                        "Failed resume consumed the result or stranded the activity");
                h.asApp(() -> atm.moveTaskToFront(h.thread, OWNER, receiverTask, 0, null));
                check(h.thread.results(receiver).equals(List.of(expected)), "Resume retry lost or duplicated the result");
            }
            check(pending.isEmpty(), "Delivered result remained queued");
        }
        System.out.println("Activity resume result recovery passed: failed send, retry, and replacement launch");
    }

    private static void affinity() throws Exception {
        for (String[] affinities : new String[][]{{"a", "a", "a"}, {"a", "b", "b"},
                {"a", "b", "a"}, {null, null, null}}) {
            Harness h = new Harness();
            Object bottom = h.record("Bottom", 21, affinities[0], "STOPPED");
            Object other = h.record("Other", 22, affinities[2], "RESUMED");
            Object middle = h.record("Middle", 21, affinities[1], "STOPPED");
            Object caller = h.record("Caller", 21, affinities[2], "STOPPED");
            Object above = h.record("Above", 21, affinities[2], "RESUMED");
            Activity activity = activity(caller);
            h.asApp(activity::finishAffinity);
            check(activity.isFinishing(), "Public finishAffinity was not acknowledged");
            h.gone(caller); h.alive(other, above);
            boolean sameMiddle = java.util.Objects.equals(affinities[1], affinities[2]);
            if (sameMiddle) h.gone(middle); else h.alive(middle);
            if (sameMiddle && java.util.Objects.equals(affinities[0], affinities[2])) h.gone(bottom);
            else h.alive(bottom);
            int events = h.thread.events.size();
            h.asApp(() -> check(!h.controller.finishActivityAffinity(token(caller)),
                    "Destroyed affinity token was acknowledged as live"));
            check(events == h.thread.events.size(), "Repeated affinity finish emitted lifecycle work");
        }
        for (boolean sharedUid : new boolean[] {true, false}) {
            String sharedIdentity = sharedUid ? OWNER + ".shared" : null;
            ApkPackage peer = code(OWNER + ".peer", sharedIdentity, sharedUid ? UID : UID + 1, null);
            Harness cross = new Harness(sharedIdentity, peer);
            Object previous = cross.record(peer, null, "Bottom", 21, "a", "INITIALIZING",
                    null, null, -1);
            Object origin = cross.record("Caller", 21, "a", "STOPPED");
            Object above = cross.record("Above", 21, "a", "RESUMED");
            cross.asApp(() -> activity(origin).finishAffinity());
            cross.gone(origin);
            cross.alive(above);
            if (sharedUid) {
                cross.gone(previous);
            } else {
                cross.alive(previous);
            }
        }
        Harness h = new Harness();
        Object root = h.record("Root", 23, "a", "STOPPED");
        Object top = h.record("Top", 23, "a", "RESUMED");
        h.thread.autoAck = false;
        h.asApp(() -> activity(top).finishAffinity());
        check((boolean) get(root, "finishing") && (boolean) get(top, "finishing"),
                "Async affinity finish did not mark all members");
        int before = h.thread.events.size();
        h.asApp(() -> check(h.controller.finishActivityAffinity(token(top)), "Pending finish was not idempotent"));
        check(before == h.thread.events.size(), "Repeated pending affinity finish duplicated a transaction");
        h.asApp(h.thread::drain); h.gone(root, top);
        check(h.thread.exits == 1, "Last finished task did not release the idle app process once");
        System.out.println("Activity finish: contiguous/null affinity, above-caller preservation, async acknowledgements and repeat calls passed");
    }

    private static void subActivities() throws Exception {
        Harness h = new Harness();
        Object parent = h.record("Parent", 31, "a", "RESUMED");
        Object match1 = h.record("Match1", 32, "b", "STOPPED", parent, null, 7);
        Object otherCode = h.record("OtherCode", 32, "b", "STOPPED", parent, null, 8);
        Object otherWho = h.record("OtherWho", 32, "b", "STOPPED", parent, "fragment", 7);
        Object otherParent = h.record("OtherParent", 33, "c", "RESUMED");
        Object notChild = h.record("NotChild", 32, "b", "STOPPED", otherParent, null, 7);
        Object match2 = h.record("Match2", 32, "b", "STOPPED", parent, null, 7);
        h.asApp(() -> activity(parent).finishActivity(7));
        h.gone(match1, match2); h.alive(parent, otherCode, otherWho, otherParent, notChild);
        List<ResultInfo> results = h.thread.results(parent);
        check(results.size() == 2, "Already-resumed parent did not receive each canceled child result");
        for (ResultInfo result : results) check(result.mRequestCode == 7 && result.mResultWho == null
                        && result.mResultCode == Activity.RESULT_CANCELED && result.mData == null,
                "Canceled child result lost its routing fields");
        h.asApp(() -> activity(parent).finishActivity(7));
        check(h.thread.results(parent).size() == 2, "Repeated child cancellation delivered another result");
        h.asApp(() -> h.controller.finishSubActivity(token(parent), "fragment", 7));
        h.gone(otherWho); h.alive(parent, otherCode, otherParent, notChild);
        results = h.thread.results(parent);
        check(results.size() == 3 && "fragment".equals(results.get(2).mResultWho),
                "Non-null resultWho did not match exactly");

        Harness paused = new Harness();
        Object receiver = paused.record("Receiver", 41, "a", "STOPPED");
        Object child = paused.record("Child", 41, "a", "RESUMED", receiver, null, 9);
        paused.asApp(() -> activity(receiver).finishActivity(9));
        paused.gone(child); paused.alive(receiver);
        check(paused.thread.results(receiver).size() == 1
                        && paused.thread.count(receiver, ResumeActivityItem.class) == 1,
                "Stopped result receiver was not resumed with its canceled result");
        int resultIndex = -1, resumeIndex = -1;
        for (int i = 0; i < paused.thread.events.size(); i++) {
            Event event = paused.thread.events.get(i);
            if (event.token != token(receiver)) continue;
            if (event.item instanceof ActivityResultItem) resultIndex = i;
            if (event.item instanceof ResumeActivityItem) resumeIndex = i;
        }
        check(resultIndex >= 0 && resultIndex < resumeIndex, "Result arrived after the parent's resume");
        System.out.println("Activity finish: child parent/resultWho/request routing, canceled results and result-before-resume passed");
    }

    private static void externalUrlResults() throws Exception {
        Harness h = new Harness();
        Object source = h.record("Caller", 51, "a", "RESUMED");
        IBinder sourceToken = token(source);
        ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
        Field opener = field(h.atmType, "sOpenExternalUrl");
        Object previousOpener = opener.get(null);
        List<String> attempts = new ArrayList<>();
        try {
            opener.set(null, (Predicate<String>) url -> {
                attempts.add(url);
                return url.startsWith("https:");
            });
            Intent web = new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.com/page"));
            Intent unavailable = new Intent(Intent.ACTION_VIEW, Uri.parse("http://example.com/unavailable-help"));
            h.asApp(() -> {
                int failedStart = atm.startActivity(h.thread, OWNER, null, unavailable, null, sourceToken,
                        "compose", 7, 0, null, null);
                check(failedStart == ActivityManager.START_INTENT_NOT_RESOLVED,
                        "A failed Windows launch reported success");
                try {
                    Instrumentation.checkStartActivityResult(failedStart, unavailable);
                    throw new AssertionError("A failed launch must surface as ActivityNotFoundException");
                } catch (ActivityNotFoundException expected) {
                    // The same exception a caller of Activity.startActivity receives.
                }
                check(atm.startActivity(h.thread, OWNER, null, web, null, sourceToken,
                                "browse", 8, 0, null, null) == ActivityManager.START_SUCCESS,
                        "An accepted Windows launch did not report success");
                check(h.thread.results(source).size() == 1,
                        "Shell acceptance fabricated an ordinary activity-result completion");
                check(atm.startActivity(h.thread, OWNER, null,
                                new Intent(web).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null,
                                sourceToken, "browseNewTask", 9, 0, null, null) == ActivityManager.START_SUCCESS,
                        "An accepted NEW_TASK Windows launch did not report success");
                check(atm.startActivity(h.thread, OWNER, null, unavailable, null, sourceToken,
                                null, -1, 0, null, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                        "A failed Windows launch without a result request reported success");
            });
            check(attempts.equals(List.of(unavailable.getDataString(), web.getDataString(),
                            web.getDataString(), unavailable.getDataString())),
                    "Windows received incorrect URLs or more than one call per request: " + attempts);
            List<ResultInfo> results = h.thread.results(source);
            check(results.size() == 2, "Each failed or NEW_TASK result request must cancel once: " + results);
            for (int i = 0; i < results.size(); i++) {
                ResultInfo result = results.get(i);
                check(result.mResultCode == Activity.RESULT_CANCELED && result.mData == null
                                && result.mCallerToken == null
                                && result.mRequestCode == List.of(7, 9).get(i)
                                && List.of("compose", "browseNewTask").get(i).equals(result.mResultWho),
                        "External URL cancellation lost its routing fields: " + result);
            }
            check(h.records.equals(List.of(source)), "External URLs created an Android activity");

            opener.set(null, (Predicate<String>) url -> {
                try {
                    set(h.process, "exiting", true);
                } catch (Exception failure) {
                    throw new AssertionError(failure);
                }
                return true;
            });
            h.asApp(() -> check(atm.startActivity(h.thread, OWNER, null,
                            new Intent(web).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null, sourceToken,
                            "afterExit", 10, 0, null, null) == ActivityManager.START_SUCCESS,
                    "The Windows launch was accepted before the caller exited"));
            check(h.thread.results(source).size() == 2, "Exit during the launch left a stale result");
        } finally {
            opener.set(null, previousOpener);
        }
        System.out.println("External URL results: Windows launch status and canceled result routing passed");
    }

    @SuppressWarnings("unchecked")
    private static void externalForwardedResults() throws Exception {
        for (int mode = 0; mode < 5; mode++) {
            Harness h = new Harness();
            Object parent = h.record("Parent", 61, "a", "RESUMED");
            Object child = h.record("Child", 61, "a", "RESUMED", parent, "original-route", 71);
            AppThread recipientThread = h.thread;
            if (mode == 4) {
                recipientThread = new AppThread();
                recipientThread.controller = h.controller;
                Object parentProcess = construct(h.processType,
                        new Class<?>[]{h.atmType, int.class, IApplicationThread.class},
                        h.atm, PID + 1, recipientThread);
                set(parentProcess, "packageName", OWNER); set(parentProcess, "processName", OWNER + ":parent");
                set(parentProcess, "uid", UID); set(parentProcess, "ready", true);
                ((List<Object>) get(h.atm, "mProcesses")).add(parentProcess);
                ((List<Object>) get(h.process, "activities")).remove(parent);
                ((List<Object>) get(parentProcess, "activities")).add(parent);
                set(parent, "app", parentProcess);
            }
            ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
            Field opener = field(h.atmType, "sOpenExternalUrl");
            Object previous = opener.get(null);
            List<String> attempts = new ArrayList<>();
            final int which = mode;
            int[] status = {Integer.MIN_VALUE};
            try {
                opener.set(null, (Predicate<String>) url -> {
                    attempts.add(url); return which != 0 && which != 4;
                });
                Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.com/forwarded"))
                        .addFlags(Intent.FLAG_ACTIVITY_FORWARD_RESULT);
                if (mode == 2) intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                h.asApp(() -> status[0] = atm.startActivity(h.thread, OWNER, null, intent, null,
                        token(child), "new-route", which == 1 ? 72 : -1, 0, null, null));
                List<ResultInfo> results = recipientThread.results(parent);
                if (mode == 1) {
                    check(status[0] == ActivityManager.START_FORWARD_AND_REQUEST_CONFLICT,
                            "Forwarding plus a new request did not reject the conflict");
                    check(attempts.isEmpty() && results.isEmpty() && h.thread.results(child).isEmpty(),
                            "Conflicting request invoked the shell or sent a result");
                    check(get(child, "resultTo") == parent, "Rejected forwarding consumed the original route");
                } else {
                    boolean failed = mode == 0 || mode == 4;
                    boolean canceled = failed || mode == 2;
                    check(status[0] == (failed ? ActivityManager.START_INTENT_NOT_RESOLVED
                            : ActivityManager.START_SUCCESS), "Forwarded launch lost the actual shell status");
                    check(attempts.size() == 1 && results.size() == (canceled ? 1 : 0),
                            "Forwarded route lost or fabricated a result");
                    if (canceled) {
                        ResultInfo result = results.get(0);
                        check(result.mRequestCode == 71 && "original-route".equals(result.mResultWho)
                                        && result.mResultCode == Activity.RESULT_CANCELED
                                        && result.mCallerToken == null && result.mData == null,
                                "Forwarding replaced the original recipient fields");
                    }
                    check(get(child, "resultTo") == null, "Forwarding did not detach the intermediate route");
                    check(h.controller.getCallingActivity(token(child)) == null
                                    && h.controller.getCallingPackage(token(child)) == null,
                            "Calling activity queries retained a transferred result route");
                    h.asApp(() -> h.controller.finishActivity(token(child), Activity.RESULT_OK, null, 0));
                    check(recipientThread.results(parent).size() == (canceled ? 1 : 0),
                            "Finishing the intermediate activity sent a duplicate result");
                }
            } finally { opener.set(null, previous); }
        }

        Harness h = new Harness();
        Object parent = h.record("Parent", 62, "a", "STOPPED");
        Object child = h.record("Child", 62, "a", "RESUMED", parent, "same-route", 73);
        Object sibling = h.record("Sibling", 62, "a", "RESUMED", parent, "same-route", 73);
        h.thread.autoAck = false;
        h.asApp(() -> {
            h.controller.finishActivity(token(child), Activity.RESULT_OK, null, 0);
            h.controller.finishActivity(token(sibling), Activity.RESULT_OK, null, 0);
        });
        List<ResultInfo> pending = (List<ResultInfo>) get(parent, "pendingResults");
        check(pending.size() == 2, "Fixture did not queue both ordinary child results");
        ResultInfo childResult = pending.get(0);
        ResultInfo siblingResult = pending.get(1);
        Object callerState = get(parent, "callerState");
        var callerSnapshot = callerState.getClass().getDeclaredMethod("get", IBinder.class);
        callerSnapshot.setAccessible(true);
        check(callerSnapshot.invoke(callerState, childResult.mCallerToken) != null,
                "Fixture did not retain the queued caller snapshot");
        Field opener = field(h.atmType, "sOpenExternalUrl");
        Object previous = opener.get(null);
        try {
            opener.set(null, (Predicate<String>) url -> false);
            Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.com/forwarded-pending"))
                    .addFlags(Intent.FLAG_ACTIVITY_FORWARD_RESULT);
            h.asApp(() -> ((ActivityTaskManagerService) h.atm).startActivity(h.thread, OWNER, null,
                    intent, null, token(child), null, -1, 0, null, null));
            check(pending.size() == 2, "Forwarding retained its stale result or removed another child's result");
            check(pending.get(0).mResultCode == Activity.RESULT_OK
                            && pending.get(1).mResultCode == Activity.RESULT_CANCELED,
                    "Pending result replacement changed the sibling's result or order");
            check(callerSnapshot.invoke(callerState, childResult.mCallerToken) == null,
                    "Forwarding retained the discarded result's caller snapshot");
            check(callerSnapshot.invoke(callerState, siblingResult.mCallerToken) != null,
                    "Forwarding removed the sibling result's caller snapshot");
        } finally { opener.set(null, previous); }
        System.out.println("External URL forwarding: original route, conflicts, ownership and pending results passed");
    }

    @SuppressWarnings("unchecked")
    private static void externalForwardedLifecycle() throws Exception {
        for (boolean accepted : new boolean[]{false, true}) {
            // Parent process dies before/during the shell call, reattaches during it,
            // loses its activity record, or rejects the result transaction.
            for (int mode = 0; mode < 5; mode++) {
                Harness h = new Harness();
                Object parent = h.record("Parent", 63, "a", mode == 4 ? "RESUMED" : "STOPPED");
                Object child = h.record("Child", 63, "a", "RESUMED", parent, "saved-route", 74);
                AppThread parentThread = new AppThread();
                parentThread.controller = h.controller;
                Object parentProcess = construct(h.processType,
                        new Class<?>[]{h.atmType, int.class, IApplicationThread.class},
                        h.atm, PID + 1, parentThread);
                set(parentProcess, "packageName", OWNER); set(parentProcess, "processName", OWNER + ":parent");
                set(parentProcess, "uid", UID); set(parentProcess, "ready", true);
                ((List<Object>) get(h.atm, "mProcesses")).add(parentProcess);
                ((List<Object>) get(h.process, "activities")).remove(parent);
                ((List<Object>) get(parentProcess, "activities")).add(parent);
                set(parent, "app", parentProcess);
                if (mode != 3) ((ActivityInfo) get(parent, "info")).flags |= ActivityInfo.FLAG_STATE_NOT_NEEDED;
                var died = h.atmType.getDeclaredMethod("processDied", h.processType);
                died.setAccessible(true);
                if (mode == 0) died.invoke(h.atm, parentProcess);
                parentThread.rejectNextResult = mode == 4;
                Field opener = field(h.atmType, "sOpenExternalUrl");
                Object previous = opener.get(null);
                final int which = mode;
                try {
                    opener.set(null, (Predicate<String>) url -> {
                        try {
                            if (which >= 1 && which <= 3) {
                                died.invoke(h.atm, parentProcess);
                                if (which == 2) {
                                    set(parent, "app", h.process);
                                    ((List<Object>) get(h.process, "activities")).add(parent);
                                }
                            }
                        } catch (Exception failure) { throw new AssertionError(failure); }
                        return accepted;
                    });
                    Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.com/saved-parent"))
                            .addFlags(Intent.FLAG_ACTIVITY_FORWARD_RESULT);
                    if (accepted) intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    int[] status = {Integer.MIN_VALUE};
                    h.asApp(() -> status[0] = ((ActivityTaskManagerService) h.atm).startActivity(h.thread,
                            OWNER, null, intent, null, token(child), null, -1, 0, null, null));
                    check(status[0] == (accepted ? ActivityManager.START_SUCCESS
                                    : ActivityManager.START_INTENT_NOT_RESOLVED),
                            "Parent lifecycle changed the actual shell launch status");
                    check(get(child, "resultTo") == null, "Parent lifecycle retained the forwarded route");
                    List<ResultInfo> pending = (List<ResultInfo>) get(parent, "pendingResults");
                    check(parentThread.results(parent).isEmpty() && h.thread.results(parent).isEmpty(),
                            "Unattached or disconnected parent received an immediate result");
                    if (mode == 3) {
                        check(!h.records.contains(parent) && pending.isEmpty(),
                                "A retired parent retained a forwarded cancellation");
                        continue;
                    }
                    check(h.records.contains(parent) && pending.size() == 1,
                            "Saved parent lost its pending cancellation: mode=" + mode);
                    ResultInfo result = pending.get(0);
                    check(result.mRequestCode == 74 && "saved-route".equals(result.mResultWho)
                                    && result.mResultCode == Activity.RESULT_CANCELED
                                    && result.mData == null && result.mCallerToken == null,
                            "Saved parent cancellation lost its routing fields");
                    if (mode == 4) died.invoke(h.atm, parentProcess);
                    if (get(parent, "app") != h.process) {
                        set(parent, "app", h.process);
                        ((List<Object>) get(h.process, "activities")).add(parent);
                    }
                    // The parent becomes foreground after its already-forwarded child exits.
                    h.asApp(() -> h.controller.finishActivity(token(child),
                            Activity.RESULT_CANCELED, null, 0));
                    check(pending.isEmpty() && h.thread.results(parent).size() == 1
                                    && h.thread.results(parent).get(0) == result,
                            "Restored parent did not consume the retained cancellation exactly once");
                } finally { opener.set(null, previous); }
            }
        }
        System.out.println("External URL forwarding: process death, reattachment, retired records and failed delivery passed");
    }

    private static void externalIntentSenderResults() throws Exception {
        Harness h = new Harness();
        Object source = h.record("Caller", 52, "a", "RESUMED");
        IBinder sourceToken = token(source);
        ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
        IActivityManager am = (IActivityManager) get(h.atm, "mAm");
        Field opener = field(h.atmType, "sOpenExternalUrl");
        Object previousOpener = opener.get(null);
        List<String> attempts = new ArrayList<>();
        Intent web = new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.com/sender"));
        Intent unavailable = new Intent(Intent.ACTION_VIEW, Uri.parse("http://example.com/unavailable-sender"));
        try {
            opener.set(null, (Predicate<String>) url -> {
                attempts.add(url);
                return url.startsWith("https:");
            });
            h.asApp(() -> {
                IIntentSender failed = am.getIntentSenderWithFeature(ActivityManager.INTENT_SENDER_ACTIVITY,
                        OWNER, null, null, null, 1, new Intent[]{unavailable}, new String[]{null},
                        PendingIntent.FLAG_IMMUTABLE, null, 0);
                check(atm.startActivityIntentSender(h.thread, failed, null, null, null, sourceToken,
                                "senderFailure", 21, 0, 0, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                        "Failed external IntentSender lost its launch error");
                List<ResultInfo> results = h.thread.results(source);
                check(results.size() == 1 && results.get(0).mRequestCode == 21
                                && "senderFailure".equals(results.get(0).mResultWho)
                                && results.get(0).mResultCode == Activity.RESULT_CANCELED
                                && results.get(0).mCallerToken == null && results.get(0).mData == null,
                        "IntentSender failure lost its authenticated holder's cancellation: " + results);

                IIntentSender once = am.getIntentSenderWithFeature(ActivityManager.INTENT_SENDER_ACTIVITY,
                        OWNER, null, null, null, 2, new Intent[]{web}, new String[]{null},
                        PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_ONE_SHOT, null, 0);
                check(atm.startActivityIntentSender(h.thread, once, null, null, null, sourceToken,
                                "senderNewTask", 22, Intent.FLAG_ACTIVITY_NEW_TASK,
                                Intent.FLAG_ACTIVITY_NEW_TASK, null) == ActivityManager.START_SUCCESS,
                        "Accepted one-shot external IntentSender reported failure");
                results = h.thread.results(source);
                check(results.size() == 2 && results.get(1).mRequestCode == 22
                                && "senderNewTask".equals(results.get(1).mResultWho)
                                && results.get(1).mResultCode == Activity.RESULT_CANCELED
                                && results.get(1).mCallerToken == null,
                        "NEW_TASK IntentSender lost its authenticated holder's cancellation: " + results);
                check(atm.startActivityIntentSender(h.thread, once, null, null, null, sourceToken,
                                "duplicate", 23, 0, 0, null) == ActivityManager.START_CANCELED,
                        "Consumed one-shot external IntentSender launched again");
                check(attempts.size() == 2 && h.thread.results(source).size() == 2,
                        "Consumed one-shot sent a duplicate Windows launch or activity result");

                IIntentSender ordinary = am.getIntentSenderWithFeature(ActivityManager.INTENT_SENDER_ACTIVITY,
                        OWNER, null, null, null, 3, new Intent[]{web}, new String[]{null},
                        PendingIntent.FLAG_IMMUTABLE, null, 0);
                check(atm.startActivityIntentSender(h.thread, ordinary, null, null, null, sourceToken,
                                "ordinary", 24, 0, 0, null) == ActivityManager.START_SUCCESS,
                        "Accepted ordinary IntentSender reported failure");
                check(h.thread.results(source).size() == 2,
                        "Ordinary IntentSender acceptance fabricated completion");

                set(source, "state", state("PAUSED"));
                check(atm.startActivityIntentSender(h.thread, failed, null, null, null, sourceToken,
                                "paused", 25, 0, 0, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                        "Paused IntentSender changed the launch failure");
                @SuppressWarnings("unchecked") List<ResultInfo> pending = (List<ResultInfo>) get(source, "pendingResults");
                check(h.thread.results(source).size() == 2 && pending.size() == 1
                                && pending.get(0).mRequestCode == 25 && pending.get(0).mCallerToken == null,
                        "Paused holder did not retain exactly one pending cancellation");
                set(source, "state", state("RESUMED"));

                int before = attempts.size();
                try {
                    atm.startActivityIntentSender(h.thread, failed, null, null, null, new Binder(),
                            "unknown", 26, 0, 0, null);
                    throw new AssertionError("Unknown holder token was accepted");
                } catch (SecurityException expected) {
                    check(attempts.size() == before, "Invalid holder token opened a Windows URL");
                }

                opener.set(null, (Predicate<String>) url -> {
                    attempts.add(url);
                    try { set(h.process, "exiting", true); }
                    catch (Exception failure) { throw new AssertionError(failure); }
                    return false;
                });
                check(atm.startActivityIntentSender(h.thread, failed, null, null, null, sourceToken,
                                "retired", 27, 0, 0, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                        "Exit during shell invocation changed the shell failure");
                check(h.thread.results(source).size() == 2 && pending.size() == 1,
                        "Retired IntentSender holder received a stale cancellation");
            });
        } finally {
            opener.set(null, previousOpener);
        }
        System.out.println("External IntentSender results: authenticated holder, one-shot, pending and stale results passed");
    }

    private static void externalUrlTargets() throws Exception {
        Harness h = new Harness();
        Object source = h.record("Caller", 53, "a", "RESUMED");
        IBinder sourceToken = token(source);
        ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
        Field opener = field(h.atmType, "sOpenExternalUrl");
        Object previousOpener = opener.get(null);
        List<String> attempts = new ArrayList<>();
        Intent web = new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.com/private"));
        try {
            opener.set(null, (Predicate<String>) url -> { attempts.add(url); return true; });
            h.asApp(() -> {
                Intent selectedMissing = new Intent(web);
                selectedMissing.setSelector(new Intent().setComponent(new ComponentName(OWNER, OWNER + ".Missing")));
                List<Intent> unresolved = List.of(
                        new Intent(web).setComponent(new ComponentName(OWNER, OWNER + ".Missing")),
                        new Intent(web).setPackage(OWNER),
                        new Intent(web).setComponent(new ComponentName(BrowserPackageSupport.PACKAGE,
                                BrowserPackageSupport.PACKAGE + ".Missing")),
                        new Intent(web).setDataAndType(web.getData(), "application/pdf"),
                        new Intent(web).addCategory("fixture.PRIVATE"),
                        new Intent(Intent.ACTION_VIEW, Uri.parse("mailto:private@example.com")).setPackage(OWNER),
                        selectedMissing);
                for (int i = 0; i < unresolved.size(); i++) {
                    Intent intent = unresolved.get(i);
                    int status = atm.startActivity(h.thread, OWNER, null, intent, intent.getType(), sourceToken,
                            "unresolved", 30 + i, 0, null, null);
                    check(status == (intent.getComponent() == null && intent.getSelector() == null
                                    ? ActivityManager.START_INTENT_NOT_RESOLVED
                                    : ActivityManager.START_CLASS_NOT_FOUND),
                            "External URL substituted an unresolved target: " + intent + " status=" + status);
                }
                check(attempts.isEmpty(), "Unresolved explicit/filter-constrained targets reached Windows");
                List<ResultInfo> results = h.thread.results(source);
                check(results.size() == unresolved.size(), "Rejected URL targets did not cancel their result requests");
                for (int i = 0; i < results.size(); i++) {
                    check(results.get(i).mRequestCode == 30 + i && results.get(i).mResultCode == Activity.RESULT_CANCELED
                                    && results.get(i).mCallerToken == null,
                            "Rejected target cancellation lost its route");
                }
                Intent selectedBrowser = new Intent(web);
                selectedBrowser.setSelector(new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.com/selection"))
                        .setPackage(BrowserPackageSupport.PACKAGE));
                for (Intent intent : List.of(web, new Intent(web).setPackage(BrowserPackageSupport.PACKAGE),
                        new Intent(web).setComponent(new ComponentName(BrowserPackageSupport.PACKAGE,
                                BrowserPackageSupport.ACTIVITY)), selectedBrowser)) {
                    check(atm.startActivity(h.thread, OWNER, null, intent, null, sourceToken,
                                    null, -1, 0, null, null) == ActivityManager.START_SUCCESS,
                            "Valid Windows browser target stopped opening");
                }
                check(attempts.equals(java.util.Collections.nCopies(4, web.getDataString())),
                        "Browser targets did not open the original URL exactly once");
            });
        } finally {
            opener.set(null, previousOpener);
        }
        System.out.println("External URL targets: explicit package/component and filter constraints passed");
    }

    @SuppressWarnings("unchecked")
    private static void externalResultOwnership() throws Exception {
        Harness h = new Harness();
        Object source = h.record("Caller", 54, "a", "RESUMED");
        Object foreign = h.record("Other", 55, "b", "RESUMED");
        AppThread otherThread = new AppThread();
        otherThread.controller = h.controller;
        Object otherProcess = construct(h.processType, new Class<?>[]{h.atmType, int.class, IApplicationThread.class},
                h.atm, PID + 1, otherThread);
        set(otherProcess, "packageName", OWNER); set(otherProcess, "processName", OWNER + ":other");
        set(otherProcess, "uid", UID); set(otherProcess, "ready", true);
        ((List<Object>) get(h.atm, "mProcesses")).add(otherProcess);
        ((List<Object>) get(h.process, "activities")).remove(foreign);
        ((List<Object>) get(otherProcess, "activities")).add(foreign);
        set(foreign, "app", otherProcess);
        ActivityTaskManagerService atm = (ActivityTaskManagerService) h.atm;
        IActivityManager am = (IActivityManager) get(h.atm, "mAm");
        Intent unavailable = new Intent(Intent.ACTION_VIEW, Uri.parse("http://example.com/unavailable-ownership"));
        final IIntentSender systemSender;
        long identity = Binder.clearCallingIdentity();
        try {
            systemSender = am.getIntentSenderWithFeature(ActivityManager.INTENT_SENDER_ACTIVITY,
                    "android", null, null, null, 4, new Intent[]{unavailable}, new String[]{null},
                    PendingIntent.FLAG_IMMUTABLE, null, 0);
        } finally { Binder.restoreCallingIdentity(identity); }
        Field opener = field(h.atmType, "sOpenExternalUrl");
        Object previousOpener = opener.get(null);
        List<String> attempts = new ArrayList<>();
        try {
            opener.set(null, (Predicate<String>) url -> { attempts.add(url); return false; });
            h.asApp(() -> {
                check(atm.startActivityIntentSender(h.thread, systemSender, null, null, null, token(source),
                                "systemSender", 41, 0, 0, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                        "System-created URL IntentSender lost its failure");
                check(h.thread.results(source).size() == 1 && h.thread.results(source).get(0).mRequestCode == 41,
                        "System-created IntentSender cancellation did not reach the holder");
                try {
                    atm.startActivityIntentSender(h.thread, systemSender, null, null, null, token(foreign),
                            "foreign", 42, 0, 0, null);
                    throw new AssertionError("Foreign-process result activity was accepted");
                } catch (SecurityException expected) {
                    check(attempts.size() == 1, "Foreign result token opened a Windows URL");
                }
                for (IBinder token : List.of(token(foreign), new Binder())) {
                    check(atm.startActivity(h.thread, OWNER, null, unavailable, null, token,
                                    "unowned", 43, 0, null, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                            "Unowned result token changed launch failure");
                }
                check(h.thread.results(source).size() == 1 && otherThread.results(foreign).isEmpty(),
                        "Launch cancellation was injected into an unowned result activity");
                opener.set(null, (Predicate<String>) url -> {
                    try { set(source, "app", otherProcess); }
                    catch (Exception failure) { throw new AssertionError(failure); }
                    return false;
                });
                check(atm.startActivityIntentSender(h.thread, systemSender, null, null, null, token(source),
                                "reattached", 44, 0, 0, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                        "Recipient reattachment changed launch failure");
                check(h.thread.results(source).size() == 1 && otherThread.results(source).isEmpty(),
                        "Result crossed to a process attached while the shell opener ran");
                set(source, "app", h.process);
                opener.set(null, (Predicate<String>) url -> false);
                java.io.PrintStream previousOut = System.out;
                boolean[] reattached = {false};
                // Force reattachment after result admission but before the Binder
                // send. Logging is an isolated test boundary, not a production hook.
                System.setOut(new java.io.PrintStream(previousOut, true) {
                    @Override public void println(String line) {
                        previousOut.println(line);
                        if (!reattached[0] && line.startsWith("system_server: scheduleTransaction ActivityResultItem to ")) {
                            reattached[0] = true;
                            try { set(source, "app", otherProcess); }
                            catch (Exception failure) { throw new AssertionError(failure); }
                        }
                    }
                });
                try {
                    check(atm.startActivityIntentSender(h.thread, systemSender, null, null, null, token(source),
                                    "dispatchRace", 45, 0, 0, null) == ActivityManager.START_INTENT_NOT_RESOLVED,
                            "Reattachment during result dispatch changed launch failure");
                } finally { System.setOut(previousOut); }
                check(reattached[0] && h.thread.results(source).size() == 2
                                && h.thread.results(source).get(1).mRequestCode == 45
                                && otherThread.results(source).isEmpty(),
                        "Admitted cancellation was redirected to a replacement application thread");
            });
        } finally {
            opener.set(null, previousOpener);
        }
        System.out.println("External URL ownership: creator/holder separation and foreign or reattached recipients passed");
    }

    private static void usagePausedLifecycle() throws Exception {
        Harness h = new Harness();
        Path directory = Files.createTempDirectory("gesher-paused-usage-");
        Path file = directory.resolve("usage.bin");
        AtomicLong clock = new AtomicLong(100);
        Object usage = construct(type("DesktopUsageStatsService"), new Class<?>[]{
                PackageManagerService.class, type("CallerIdentity"), Path.class, LongSupplier.class},
                h.pm, get(get(h.atm, "mAm"), "mCallers"), file, (LongSupplier) clock::get);
        Object history = get(usage, "mHistory");
        set(h.atm, "mUsageStats", usage);
        try {
            Object record = h.record("Top", 1, "a", "LAUNCHING");
            set(record, "launchingPaused", true);
            // The real covered-launch path sends LaunchActivityItem followed by
            // PauseActivityItem. Exercise its owned acknowledgement without
            // inserting a fictitious resumed acknowledgement in this fixture.
            h.asApp(() -> h.controller.activityPaused(token(record)));
            clock.set(200);
            set(record, "state", state("STOPPING"));
            h.asApp(() -> h.controller.activityStopped(token(record), null, null, null, null));
            clock.set(300);
            set(record, "state", state("STARTED"));
            h.asApp(() -> h.controller.activityPaused(token(record)));
            clock.set(400);
            set(record, "state", state("STOPPING"));
            h.asApp(() -> h.controller.activityStopped(token(record), null, null, null, null));

            IUsageStatsManager service = (IUsageStatsManager) usage;
            @SuppressWarnings("unchecked")
            List<UsageStats> totals = service.queryUsageStats(UsageStatsManager.INTERVAL_DAILY,
                    100, 401, OWNER, 0).getList();
            UsageStats total = totals.stream().filter(t -> OWNER.equals(t.getPackageName()))
                    .findFirst().orElseThrow();
            check(total.getTotalTimeInForeground() == 0 && total.getTotalTimeVisible() == 200,
                    "Owned LAUNCHING/STARTED pause acknowledgements lost visible time");
            check(total.mLaunchCount == 0, "Paused-only lifecycle fabricated a resume count");
            var snapshot = history.getClass().getDeclaredMethod("snapshot");
            snapshot.setAccessible(true);
            Object image = snapshot.invoke(history);
            List<?> events = (List<?>) get(image, "events");
            check(events.size() == 4, "ATM paused lifecycle did not record four real transitions");
            check(get(events.get(0), "state").toString().equals("PAUSED")
                    && get(events.get(2), "state").toString().equals("PAUSED"),
                    "ATM pause acknowledgements were rewritten as resumes");
            check(get(events.get(0), "id").equals(get(events.get(2), "id")),
                    "The same ActivityRecord changed usage instance identity after STOPPED");
            h.asApp(() -> check(service.queryUsageStats(UsageStatsManager.INTERVAL_DAILY,
                    100, 401, OWNER, 0) == null, "History granted global usage access to an unprivileged owner"));

            long identity = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long) UID << 32) | (PID + 1));
                try {
                    h.controller.activityPaused(token(record));
                    throw new AssertionError("Unregistered caller supplied a usage lifecycle acknowledgement");
                } catch (SecurityException expected) { checks++; }
            } finally { Binder.restoreCallingIdentity(identity); }
            h.asApp(() -> h.controller.activityDestroyed(token(record)));
            h.asApp(() -> h.controller.activityPaused(token(record)));
            check(((List<?>) get(snapshot.invoke(history), "events")).size() == 4,
                    "A foreign or retired callback appended usage events");
        } finally {
            ((AutoCloseable) history).close();
            Files.deleteIfExists(file);
            Files.delete(directory);
        }
    }

    @SuppressWarnings("unchecked")
    private static void usageAccessModes() throws Exception {
        String sharedPackage = OWNER + ".shared";
        String sharedUserId = "fixture.usage.shared";
        String foreignPackage = OWNER + ".foreign";
        ApkPackage foreign = code(foreignPackage);
        set(foreign, "mUid", UID + 1);
        // The owner and sibling represent admitted identities in the same UID.
        Harness h = new Harness(sharedUserId, code(sharedPackage, sharedUserId), foreign);
        set(h.process, "packageCode", h.apk);
        if (!binder) {
            // Host framework classes do not include AssetManager's framework-res.
            // This is the exact Android 16 manifest declaration; both the grant
            // evaluator and AppOps below are the actual composed production services.
            Object catalog = get(h.pm.permissions(), "mCatalog");
            java.util.Map<String, PermissionInfo> framework =
                    (java.util.Map<String, PermissionInfo>) get(catalog, "mFramework");
            PermissionInfo info = new PermissionInfo();
            info.name = android.Manifest.permission.PACKAGE_USAGE_STATS;
            info.packageName = "android";
            info.protectionLevel = PermissionInfo.PROTECTION_SIGNATURE
                    | PermissionInfo.PROTECTION_FLAG_PRIVILEGED | PermissionInfo.PROTECTION_FLAG_DEVELOPMENT
                    | PermissionInfo.PROTECTION_FLAG_APPOP | PermissionInfo.PROTECTION_FLAG_RETAIL_DEMO;
            framework.put(info.name, info);
            set(catalog, "mLoaded", true);
        }
        Path directory = Files.createTempDirectory("gesher-usage-access-");
        Path file = directory.resolve("usage.bin");
        AtomicReference<Runnable> beforeRead = new AtomicReference<>();
        IUsageStatsManager usage = (IUsageStatsManager) construct(type("DesktopUsageStatsService"),
                new Class<?>[]{PackageManagerService.class, type("CallerIdentity"), Path.class, LongSupplier.class},
                h.pm, get(get(h.atm, "mAm"), "mCallers"), file, (LongSupplier) () -> {
                    Runnable action = beforeRead.getAndSet(null);
                    if (action != null) action.run();
                    return 100L;
                });
        Object history = get(usage, "mHistory");
        set(h.atm, "mUsageStats", usage);
        AppOpsService ops = h.pm.appOps();
        final int op = AppOpsManager.OP_GET_USAGE_STATS;
        try {
            Object record = h.record("Top", 1, "a", "STARTED");
            h.asApp(() -> h.controller.activityPaused(token(record)));
            h.asApp(() -> {
                check(usage.queryUsageStats(0, 100, 101, OWNER, 0) == null,
                        "DEFAULT without the Android calling permission granted Usage Access");
                check(usage.queryEventsForPackage(100, 101, OWNER) != null,
                        "Own-package event access incorrectly requires global Usage Access");
                check(!usage.queryEventsForPackage(100, 101, sharedPackage).hasNextEvent(),
                        "Self query for a shared-UID package returned the process package's events");
                try {
                    usage.queryEventsForPackage(100, 101, foreignPackage);
                    throw new AssertionError("Self query accepted a package belonging to another UID");
                } catch (SecurityException expected) { checks++; }
            });
            ops.setMode(op, UID, OWNER, AppOpsManager.MODE_ALLOWED);
            h.asApp(() -> {
                check(usage.queryUsageStats(0, 100, 101, OWNER, 0).getList().size() == 1,
                        "An actual allowed AppOps mode did not authorize usage statistics");
                check(usage.queryEvents(100, 101, OWNER) != null
                                && usage.queryConfigurationStats(0, 100, 101, OWNER).getList().isEmpty()
                                && usage.queryEventStats(0, 100, 101, OWNER).getList().isEmpty(),
                        "Allowed mode was not applied consistently to global usage queries");
            });
            ops.setMode(op, UID, OWNER, AppOpsManager.MODE_DEFAULT);
            h.pm.permissions().grantRuntimePermission(OWNER, android.Manifest.permission.PACKAGE_USAGE_STATS,
                    "default:0", 0);
            h.asApp(() -> {
                check(h.pm.permissions().checkPermission(OWNER, android.Manifest.permission.PACKAGE_USAGE_STATS,
                        "default:0", 0) == PackageManager.PERMISSION_GRANTED, "Real development permission grant failed");
                check(usage.queryUsageStats(0, 100, 101, OWNER, 0) != null,
                        "DEFAULT did not fall back to the real calling permission");
            });
            ops.setMode(op, UID, OWNER, AppOpsManager.MODE_IGNORED);
            h.asApp(() -> check(usage.queryUsageStats(0, 100, 101, OWNER, 0) == null
                            && usage.queryEvents(100, 101, OWNER) == null
                            && usage.queryConfigurationStats(0, 100, 101, OWNER) == null
                            && usage.queryEventStats(0, 100, 101, OWNER) == null,
                    "Explicit ignored mode did not override the permission grant"));
            h.asApp(() -> check(usage.queryEventsForPackage(100, 101, OWNER) != null,
                    "Ignored global Usage Access blocked the caller's own events"));
            ops.setMode(op, UID, OWNER, AppOpsManager.MODE_ERRORED);
            h.asApp(() -> {
                try {
                    usage.queryUsageStats(0, 100, 101, OWNER, 0);
                    throw new AssertionError("AppOpsManager.noteOp errored-mode exception was suppressed");
                } catch (SecurityException expected) { checks++; }
                try {
                    usage.queryEventsForPackage(100, 101, OWNER);
                    throw new AssertionError("Own-package query suppressed the noteOp errored-mode exception");
                } catch (SecurityException expected) { checks++; }
            });
            ops.setMode(op, UID, OWNER, AppOpsManager.MODE_ALLOWED);
            ops.setUidMode(op, UID, AppOpsManager.MODE_IGNORED);
            h.asApp(() -> check(usage.queryUsageStats(0, 100, 101, OWNER, 0) == null,
                    "The actual UID AppOps denial did not take precedence over package mode"));
            ops.setUidMode(op, UID, AppOpsManager.MODE_DEFAULT);
            h.asApp(() -> check(usage.queryUsageStats(0, 100, 101, OWNER, 0) != null,
                    "Clearing the UID override did not restore the allowed package mode"));
            long identity = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long) UID << 32) | (PID + 1));
                try {
                    usage.queryUsageStats(0, 100, 101, OWNER, 0);
                    throw new AssertionError("An unregistered PID used a genuine mode for another process");
                } catch (SecurityException expected) { checks++; }
            } finally { Binder.restoreCallingIdentity(identity); }
            ops.setMode(op, UID, sharedPackage, AppOpsManager.MODE_IGNORED);
            ApkPackage retiring = h.pm.get(sharedPackage);
            var beginRemoval = PackageManagerService.class.getDeclaredMethod("beginPackageRemoval", ApkPackage.class);
            var endRemoval = PackageManagerService.class.getDeclaredMethod("endPackageRemoval", ApkPackage.class);
            beginRemoval.setAccessible(true); endRemoval.setAccessible(true);
            beforeRead.set(() -> {
                try { beginRemoval.invoke(h.pm, retiring); }
                catch (ReflectiveOperationException failure) { throw new AssertionError(failure); }
            });
            try {
                h.asApp(() -> {
                    try {
                        usage.queryEventsForPackage(100, 101, sharedPackage);
                        throw new AssertionError("Denied global access bypassed retirement during the self-event snapshot");
                    } catch (SecurityException expected) { checks++; }
                });
            } finally {
                beforeRead.set(null);
                endRemoval.invoke(h.pm, retiring);
            }
        } finally {
            ((AutoCloseable) history).close();
            Files.deleteIfExists(file);
            Files.delete(directory);
        }
    }

    private record UsageRow(long time, String pkg, String cls, int id, int event) { }
    private interface UsageQuery { UsageEvents run() throws Exception; }
    private static volatile long usageSink;

    private static List<UsageRow> usageRows(Iterable<UsageRow> model, long begin, long end,
            Set<String> packages, int event) {
        List<UsageRow> rows = new ArrayList<>();
        for (UsageRow row : model) {
            if (row.time >= begin && row.time < end && (packages.isEmpty() || packages.contains(row.pkg))
                    && (event == 0 || event == row.event)) rows.add(row);
        }
        return rows;
    }

    private static long verifyUsage(UsageEvents result, List<UsageRow> expected) {
        check(result != null, "Authorized usage query returned null");
        UsageEvents.Event actual = new UsageEvents.Event();
        long checksum = 0;
        for (UsageRow row : expected) {
            check(result.getNextEvent(actual), "Usage query lost a lifecycle event");
            check(actual.getTimeStamp() == row.time && actual.getInstanceId() == row.id,
                    "Usage query changed event time/order/instance");
            check(row.pkg.equals(actual.getPackageName()) && row.cls.equals(actual.getClassName())
                            && actual.getEventType() == row.event,
                    "Usage query changed the authenticated package/class/state");
            checksum += actual.getTimeStamp() * 31 + actual.getInstanceId() * 7 + actual.getEventType();
        }
        check(!result.getNextEvent(actual) && !result.hasNextEvent(), "Usage query leaked an extra event");
        return checksum;
    }

    private static void measureUsage(String name, UsageQuery query, List<UsageRow> expected,
            int repeats, long perQueryBudget) throws Exception {
        if (binder) { verifyUsage(query.run(), expected); return; }
        // Optional host-only counters are reached by reflection so ART has no management dependency.
        Object bean = Class.forName("java.lang.management.ManagementFactory")
                .getMethod("getThreadMXBean").invoke(null);
        Class<?> extended = Class.forName("com.sun.management.ThreadMXBean");
        Class<?> common = Class.forName("java.lang.management.ThreadMXBean");
        check((Boolean) extended.getMethod("isThreadAllocatedMemorySupported").invoke(bean),
                "Host allocation counter is unavailable");
        extended.getMethod("setThreadAllocatedMemoryEnabled", boolean.class).invoke(bean, true);
        common.getMethod("setThreadCpuTimeEnabled", boolean.class).invoke(bean, true);
        var heap = extended.getMethod("getThreadAllocatedBytes", long.class);
        var cpu = common.getMethod("getCurrentThreadCpuTime");
        long id = Thread.currentThread().getId();
        for (int i = 0; i < Math.min(repeats, 256); i++) usageSink = verifyUsage(query.run(), expected);
        long allocatedBefore = (Long) heap.invoke(bean, id), cpuBefore = (Long) cpu.invoke(bean);
        long started = System.nanoTime(), checksum = 0;
        for (int i = 0; i < repeats; i++) checksum += verifyUsage(query.run(), expected);
        long elapsed = System.nanoTime() - started;
        long cpuNanos = (Long) cpu.invoke(bean) - cpuBefore;
        long heapBytes = (Long) heap.invoke(bean, id) - allocatedBefore;
        usageSink = checksum;
        System.out.println("USAGE_QUERY_RESOURCE {\"workload\":\"" + name + "\",\"queries\":" + repeats
                + ",\"events_per_query\":" + expected.size() + ",\"heap_bytes\":" + heapBytes
                + ",\"cpu_ns\":" + cpuNanos + ",\"elapsed_ns\":" + elapsed
                + ",\"checksum\":" + checksum + "}");
        if (!Boolean.getBoolean("gesher.usage.query.baseline")) {
            check(heapBytes <= perQueryBudget * repeats,
                    "Usage query allocation still scales with the unselected event suffix: " + name);
        }
    }

    @SuppressWarnings({"unchecked", "rawtypes"})
    private static void usageQueryResources() throws Exception {
        String other = OWNER + ".query.peer";
        ApkPackage peer = code(other); set(peer, "mUid", UID + 1);
        Harness h = new Harness((String) null, peer);
        set(h.process, "packageCode", h.apk);
        Path directory = Files.createTempDirectory("gesher-usage-query-service-");
        Path file = directory.resolve("usage.bin");
        AtomicLong clock = new AtomicLong(100);
        Object implementation = construct(type("DesktopUsageStatsService"),
                new Class<?>[]{PackageManagerService.class, type("CallerIdentity"), Path.class, LongSupplier.class},
                h.pm, get(get(h.atm, "mAm"), "mCallers"), file, (LongSupplier) clock::get);
        Object history = get(implementation, "mHistory");
        try {
            IUsageStatsManager direct = (IUsageStatsManager) implementation;
            IUsageStatsManager service;
            if (binder) {
                IBinder target = StandIn.of(IUsageStatsManager.class, direct).asBinder();
                service = IUsageStatsManager.Stub.asInterface(new Binder() {
                    @Override public IInterface queryLocalInterface(String descriptor) { return null; }
                    @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                            throws RemoteException { return target.transact(code, data, reply, flags); }
                });
            } else service = direct;
            Class<? extends Enum> states = type("ActivityUsageHistory$State").asSubclass(Enum.class);
            Object resumed = Enum.valueOf(states, "RESUMED"), paused = Enum.valueOf(states, "PAUSED");
            var transition = implementation.getClass().getDeclaredMethod("transition",
                    Object.class, String.class, String.class, states);
            transition.setAccessible(true);
            Object[] tokens = new Object[32]; String[] classes = new String[32];
            for (int i = 0; i < tokens.length; i++) { tokens[i] = new Object(); classes[i] = "Activity" + i; }
            ArrayDeque<UsageRow> model = new ArrayDeque<>();
            final int transitions = 24_000;
            for (int i = 0; i < transitions; i++) {
                int actor = i % tokens.length;
                String pkg = (actor & 1) == 0 ? OWNER : other;
                boolean foreground = (i / tokens.length & 1) == 0;
                clock.set(100 + i / 4);
                transition.invoke(implementation, tokens[actor], pkg, classes[actor], foreground ? resumed : paused);
                if (model.size() == 12_000) model.removeFirst();
                model.addLast(new UsageRow(clock.get(), pkg, classes[actor], actor + 1,
                        foreground ? UsageEvents.Event.ACTIVITY_RESUMED : UsageEvents.Event.ACTIVITY_PAUSED));
            }
            long end = clock.get() + 1, recent = end - 5;
            List<UsageRow> latest = usageRows(model, recent, end, Set.of(), 0);
            check(latest.size() == 20, "Recent query workload did not contain twenty real events");
            measureUsage("recent-global", () -> service.queryEvents(recent, end, OWNER), latest, 1_000, 16_384);
            measureUsage("empty-future", () -> service.queryEvents(end, end + 1, OWNER), List.of(), 1_000, 4_096);
            UsageEventsQuery filtered = new UsageEventsQuery.Builder(end - 64, end)
                    .setPackageNames(OWNER).setEventTypes(UsageEvents.Event.ACTIVITY_RESUMED).build();
            List<UsageRow> filteredRows = usageRows(model, end - 64, end, Set.of(OWNER), UsageEvents.Event.ACTIVITY_RESUMED);
            measureUsage("package-type-window", () -> service.queryEventsWithFilter(filtered, OWNER),
                    filteredRows, 1_000, 32_768);
            UsageEventsQuery absent = new UsageEventsQuery.Builder(1, end).setPackageNames("no.such.package").build();
            measureUsage("absent-package-wide", () -> service.queryEventsWithFilter(absent, OWNER),
                    List.of(), 256, 4_096);
            measureUsage("full-global-control", () -> service.queryEvents(1, end, OWNER),
                    new ArrayList<>(model), 8, 3_500_000);
            verifyUsage(service.queryEvents(end, recent, OWNER), List.of());
            h.asApp(() -> verifyUsage(service.queryEventsForPackage(recent, end, OWNER),
                    usageRows(model, recent, end, Set.of(OWNER), 0)));
            h.asApp(() -> {
                check(service.queryEvents(recent, end, OWNER) == null, "Filtered query bypassed usage access");
                try {
                    service.queryEventsForPackage(recent, end, other);
                    throw new AssertionError("Self query admitted a foreign package identity");
                } catch (SecurityException expected) { checks++; }
            });
            System.out.println("Usage query service contracts passed: actual public result iteration, "
                    + (binder ? "generated AIDL/Parcel transport" : "controlled host native identity; no Parcel transport"));
        } finally {
            ((AutoCloseable) history).close();
            Files.deleteIfExists(file);
            Files.delete(directory);
        }
    }

    public static int run(boolean realBinder, String group) throws Exception {
        binder = realBinder; checks = 0;
        if (group.equals("all") || group.equals("task")) removeTask();
        if (group.equals("all") || group.equals("uri")) {
            activityResultUriGrants();
            resultGrantLockOrder();
            startGrantLockOrder();
            requiredCallerContentUriPermission();
        }
        if (group.equals("all") || group.equals("resume")) resumeResultRecovery();
        if (group.equals("all") || group.equals("affinity")) affinity();
        if (group.equals("all") || group.equals("sub")) subActivities();
        if (group.equals("all")) externalUrlResults();
        if (group.equals("all")) externalForwardedResults();
        if (group.equals("all")) externalForwardedLifecycle();
        if (group.equals("all")) externalIntentSenderResults();
        if (group.equals("all")) externalUrlTargets();
        if (group.equals("all")) externalResultOwnership();
        if (group.equals("all") || group.equals("usage")) {
            usagePausedLifecycle();
            usageAccessModes();
        }
        if (group.equals("all") || group.equals("usage-query")) usageQueryResources();
        return checks;
    }
}
