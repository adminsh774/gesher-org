/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.content.Intent;
import android.os.PowerManager;
import android.os.UserHandle;

import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeSet;

/**
 * The user's power allowlist: the apps whose battery optimization the user turned off
 * (Android's "Unrestricted" battery use, DeviceIdleController's user allowlist), with the
 * Control Center's switch ({@link SpecialAccess}). An app's
 * ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS request opens that switch ({@link
 * SettingsIntents}); as Android 16's RequestIgnoreBatteryOptimizations, the request
 * answers no result and the app reads the decision back.
 *
 * <p>A Windows PC applies none of Android's battery optimizations (no Doze, App Standby
 * or background restriction), so a member runs as every app does. Membership changes
 * what Android ties to it: PowerManager.isIgnoringBatteryOptimizations and the allowlist
 * queries report it ({@link DeviceIdleController}), registered receivers hear
 * ACTION_POWER_SAVE_WHITELIST_CHANGED, and a member's uid is exempt from the exact-alarm
 * permission ({@link ExactAlarmAccess#exempt}, AOSP isExemptFromExactAlarmPermissionNoLock).
 * Apps read the first to decide whether to do background work themselves (Aurora Store
 * installs updates in the background only for a member).
 *
 * <p>Membership is by package name, as AOSP's user allowlist, for the installation the
 * user decided about ({@link PackageChoiceStore}): an update keeps it, an uninstall drops
 * it (AOSP removes a package on an ACTION_PACKAGE_REMOVED that is not a replacement).
 * Apps cannot change it: AOSP requires DEVICE_POWER, which Gesher grants no app; only
 * the host shell's special access command writes it.
 */
final class PowerAllowlist {
    private static final int MAGIC = 0x47504131; // GPA1

    private final PackageManagerService mPm;
    private final PackageChoiceStore mStore;

    /** Durable in {@code file}; in memory only when {@code file} is null. */
    PowerAllowlist(PackageManagerService pm, Path file) {
        mPm = pm;
        mStore = file == null ? new PackageChoiceStore() : new PackageChoiceStore(file, MAGIC);
    }

    private static boolean current(ApkPackage pkg, PackageChoiceStore.Choice choice) {
        String owner = pkg.enabledStateOwner();
        return choice != null && choice.allowed() && owner != null && owner.equals(choice.owner());
    }

    private boolean installed(ApkPackage pkg) {
        return pkg != null && mPm.get(pkg.packageName) == pkg && !mPm.isRemovalPending(pkg.packageName);
    }

    /** Whether the user allowlisted this installation, while it is the package's current one. */
    boolean contains(ApkPackage pkg) {
        return installed(pkg) && current(pkg, mStore.get(pkg.packageName));
    }

    /** Whether the installed package of this name is on the user's allowlist. */
    boolean contains(String packageName) {
        return packageName != null && contains(mPm.get(packageName));
    }

    /** The installed members, by package name. */
    List<ApkPackage> members() {
        List<ApkPackage> result = new ArrayList<>();
        for (var row : mStore.snapshot().entrySet()) {
            ApkPackage pkg = mPm.get(row.getKey());
            if (installed(pkg) && current(pkg, row.getValue())) result.add(pkg);
        }
        return result;
    }

    /** The members' app ids, sorted and distinct, as DeviceIdleController's id arrays. */
    int[] appIds() {
        TreeSet<Integer> ids = new TreeSet<>();
        for (ApkPackage pkg : members()) ids.add(UserHandle.getAppId(pkg.uid()));
        int[] result = new int[ids.size()];
        int index = 0;
        for (int id : ids) result[index++] = id;
        return result;
    }

    /**
     * Whether a member shares this uid's app id. AOSP exempts the whole app id
     * (DeviceIdleController.LocalService.isAppOnWhitelist), so every package of a shared
     * uid with a member is exempt.
     */
    boolean containsAppId(int uid) {
        int appId = UserHandle.getAppId(uid);
        for (ApkPackage pkg : members()) {
            if (UserHandle.getAppId(pkg.uid()) == appId) return true;
        }
        return false;
    }

    /**
     * The user's choice for this installation. False, with nothing written, when the
     * package was replaced or is being removed meanwhile; IllegalStateException when the
     * choice cannot be saved (nothing changes then).
     */
    boolean set(ApkPackage expected, boolean member) {
        boolean changed;
        synchronized (mPm) {
            if (!installed(expected)) return false;
            String owner = expected.enabledStateOwner();
            if (owner == null) return false;
            changed = contains(expected) != member;
            Map<String, PackageChoiceStore.Choice> changes = stale();
            changes.put(expected.packageName,
                    member ? new PackageChoiceStore.Choice(owner, true) : null);
            mStore.commit(changes);
        }
        if (changed) changed();
        return true;
    }

    /** Rows of packages since removed or reinstalled: reclaimed by the next commit. */
    private Map<String, PackageChoiceStore.Choice> stale() {
        Map<String, PackageChoiceStore.Choice> changes = new HashMap<>();
        for (var row : mStore.snapshot().entrySet()) {
            ApkPackage pkg = mPm.get(row.getKey());
            String owner = pkg == null ? null : pkg.enabledStateOwner();
            if (owner == null || !owner.equals(row.getValue().owner())) changes.put(row.getKey(), null);
        }
        return changes;
    }

    /** AOSP reportPowerSaveWhitelistChangedLocked: the device's registered receivers. */
    private void changed() {
        Services.Created services = Services.sLast;
        if (services == null || services.pm != mPm) return;
        Intent intent = new Intent(PowerManager.ACTION_POWER_SAVE_WHITELIST_CHANGED)
                .addFlags(Intent.FLAG_RECEIVER_REGISTERED_ONLY);
        try {
            services.am.sendBroadcastFor("android", intent, null);
        } catch (RuntimeException failure) {
            SystemServer.log("power allowlist: change broadcast failed: " + failure);
        }
    }
}
