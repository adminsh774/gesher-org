/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.IDeviceIdleController;

import java.util.ArrayList;
import java.util.List;

/**
 * The desktop has no Android Doze controller and no system power allowlist. The user's
 * allowlist is the apps whose battery optimization the user turned off in the Control
 * Center ({@link PowerAllowlist}): the user and full lists, the app id arrays and the
 * membership checks (PowerManager.isIgnoringBatteryOptimizations) report it, as AOSP's
 * DeviceIdleController reports its user allowlist. Package names follow the caller's
 * package visibility (AOSP filterAppAccess); the app id arrays are not filtered, as in
 * AOSP. There is no temporary allowlist.
 *
 * <p>Administrative changes still fail synchronously. Android requires DEVICE_POWER or
 * CHANGE_DEVICE_IDLE_TEMP_WHITELIST, which Gesher grants no app; Gesher shares a uid
 * between apps and the server, so checking that uid (or an app-supplied package name)
 * cannot establish the privileged caller Android requires. The user changes the
 * allowlist through the host shell's special access command, never through this Binder.
 */
final class DeviceIdleController extends IDeviceIdleController.Default {
    private final PowerAllowlist mAllowlist;
    private final PackageManagerService mPm;
    private final CallerIdentity mCallers;

    /** No user allowlist (fixtures that construct the service alone). */
    DeviceIdleController() {
        this(null, null, null);
    }

    DeviceIdleController(PowerAllowlist allowlist, PackageManagerService pm, CallerIdentity callers) {
        mAllowlist = allowlist;
        mPm = pm;
        mCallers = callers;
    }

    private static SecurityException denied() {
        return new SecurityException("Power allowlist administration requires a trusted "
                + "DEVICE_POWER or CHANGE_DEVICE_IDLE_TEMP_WHITELIST caller; "
                + "Gesher does not expose Android idle administration to applications");
    }

    /** Whether the caller may know about {@code target} (AOSP filterAppAccess). */
    private boolean visible(String target) {
        if (mCallers == null || mPm == null || mCallers.isSystem()) return true;
        String caller;
        try {
            caller = mCallers.callerPackage();
        } catch (SecurityException unknown) {
            return false;  // an unrecognized remote caller sees no package
        }
        return caller.equals(target) || mPm.canSeeInstalledPackage(caller, target);
    }

    private boolean member(String name) {
        return mAllowlist != null && name != null && mAllowlist.contains(name) && visible(name);
    }

    private String[] userAllowlist() {
        if (mAllowlist == null) return new String[0];
        List<String> names = new ArrayList<>();
        for (ApkPackage pkg : mAllowlist.members()) {
            if (visible(pkg.packageName)) names.add(pkg.packageName);
        }
        return names.toArray(new String[0]);
    }

    private int[] appIds() {
        return mAllowlist == null ? new int[0] : mAllowlist.appIds();
    }

    @Override public String[] getRemovedSystemPowerWhitelistApps() { return new String[0]; }
    @Override public String[] getSystemPowerWhitelistExceptIdle() { return new String[0]; }
    @Override public String[] getSystemPowerWhitelist() { return new String[0]; }
    // With no system allowlist, the full lists are the user's (AOSP appends it to them).
    @Override public String[] getUserPowerWhitelist() { return userAllowlist(); }
    @Override public String[] getFullPowerWhitelistExceptIdle() { return userAllowlist(); }
    @Override public String[] getFullPowerWhitelist() { return userAllowlist(); }
    @Override public int[] getAppIdWhitelistExceptIdle() { return appIds(); }
    @Override public int[] getAppIdWhitelist() { return appIds(); }
    @Override public int[] getAppIdUserWhitelist() { return appIds(); }
    @Override public int[] getAppIdTempWhitelist() { return new int[0]; }
    @Override public boolean isPowerSaveWhitelistExceptIdleApp(String name) { return member(name); }
    @Override public boolean isPowerSaveWhitelistApp(String name) { return member(name); }

    @Override public void addPowerSaveWhitelistApp(String name) { throw denied(); }
    @Override public int addPowerSaveWhitelistApps(List<String> names) { throw denied(); }
    @Override public void removePowerSaveWhitelistApp(String name) { throw denied(); }
    @Override public void removeSystemPowerWhitelistApp(String name) { throw denied(); }
    @Override public void restoreSystemPowerWhitelistApp(String name) { throw denied(); }
    @Override public void addPowerSaveTempWhitelistApp(String name, long duration, int userId,
            int reasonCode, String reason) { throw denied(); }
    @Override public long addPowerSaveTempWhitelistAppForMms(String name, int userId,
            int reasonCode, String reason) { throw denied(); }
    @Override public long addPowerSaveTempWhitelistAppForSms(String name, int userId,
            int reasonCode, String reason) { throw denied(); }
    @Override public long whitelistAppTemporarily(String name, int userId,
            int reasonCode, String reason) { throw denied(); }
    @Override public void exitIdle(String reason) { throw denied(); }
}
