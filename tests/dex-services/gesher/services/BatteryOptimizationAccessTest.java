/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.Manifest;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.os.DeviceIdleManager;
import android.os.IBinder;
import android.os.IDeviceIdleController;
import android.os.PowerExemptionManager;
import android.os.UserHandle;
import com.gesher.server.ApkPackage;
import com.gesher.server.PackageManagerService;
import com.gesher.server.StandIn;
import java.io.File;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Collection;
import java.util.List;
import java.util.UUID;
import static gesher.services.ClipboardFixture.*;

/**
 * The Control Center's battery optimization switch (SpecialAccess
 * settings:ignore_battery_optimizations) over the real PM, the production PowerAllowlist
 * and DeviceIdleController, read back through Android's own PowerExemptionManager (what
 * PowerManager.isIgnoringBatteryOptimizations calls) over generated Binder parcels, and
 * the exact-alarm exemption it carries. Only APK metadata is a fixture.
 */
public final class BatteryOptimizationAccessTest {
    private static int checks;
    private static final String POWER = "fixture.power.app", PLAIN = "fixture.power.plain";
    private static final int POWER_UID = 12951, PLAIN_UID = 12952;
    private static final String BATTERY = "settings:ignore_battery_optimizations";
    private static final Class<?>[] MEMBER = {ApkPackage.class};
    private static final Class<?>[] CHOICE = {ApkPackage.class, boolean.class};

    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
        checks++;
    }
    private static void rejects(Class<? extends Throwable> expected, Checked work) throws Exception {
        try { work.run(); }
        catch (Throwable failure) {
            while (failure instanceof InvocationTargetException wrapped) failure = wrapped.getCause();
            if (expected.isInstance(failure)) { checks++; return; }
            throw new AssertionError("Expected " + expected.getSimpleName() + ", got " + failure, failure);
        }
        throw new AssertionError("Expected " + expected.getSimpleName());
    }
    private static Object invokeStatic(Class<?> type, String name, Object... args) throws Exception {
        for (Method method : type.getDeclaredMethods()) {
            if (method.getName().equals(name) && method.getParameterCount() == args.length) {
                method.setAccessible(true);
                try { return method.invoke(null, args); }
                catch (InvocationTargetException e) {
                    if (e.getCause() instanceof Exception cause) throw cause;
                    throw e;
                }
            }
        }
        throw new NoSuchMethodException(name);
    }
    private static List<String> rows(PackageManagerService pm, String pkg) throws Exception {
        Class<?> access = type("SpecialAccess");
        return List.of((String[])invokeStatic(access, "rows", invokeStatic(access, "query", pm, pkg)));
    }
    private static String setAccess(PackageManagerService pm, String pkg, String op, boolean allow) throws Exception {
        Object entry = invokeStatic(type("SpecialAccess"), "set", pm, pkg, op, allow);
        Method row = entry.getClass().getDeclaredMethod("row"); row.setAccessible(true);
        return (String)row.invoke(entry);
    }

    public static int run() throws Exception {
        checks = 0;
        ApkPackage power = pkg(POWER, POWER_UID, (byte)21, Manifest.permission.REQUEST_IGNORE_BATTERY_OPTIMIZATIONS);
        ApkPackage plain = pkg(PLAIN, PLAIN_UID, (byte)22);
        PackageManagerService pm = (PackageManagerService)make(PackageManagerService.class,
                new Class<?>[]{Collection.class, boolean.class}, List.of(power, plain), false);
        set(pm, "mPackageEventSender", (java.util.function.Consumer<Intent>)event -> { });

        Object allowlist = call(pm, "powerAllowlist", new Class<?>[0]);
        Object implementation = make(type("DeviceIdleController"),
                new Class<?>[]{type("PowerAllowlist"), PackageManagerService.class, type("CallerIdentity")},
                allowlist, pm, null);
        IBinder binder;
        StandIn.setStrict(true);
        try {
            binder = StandIn.of(IDeviceIdleController.class, (IDeviceIdleController)implementation).asBinder();
        } finally {
            StandIn.setStrict(false);
        }
        IDeviceIdleController idle = IDeviceIdleController.Stub.asInterface(parcelTransport(binder));
        DeviceIdleManager idleManager = new DeviceIdleManager(null, idle);
        Context context = new ContextWrapper(null) {
            @Override public String getSystemServiceName(Class<?> c) {
                return c == DeviceIdleManager.class ? Context.DEVICE_IDLE_CONTROLLER : null;
            }
            @Override public Object getSystemService(String name) {
                return Context.DEVICE_IDLE_CONTROLLER.equals(name) ? idleManager : null;
            }
        };
        // PowerManager.isIgnoringBatteryOptimizations is PowerExemptionManager.isAllowListed(pkg, true).
        PowerExemptionManager exemptions = new PowerExemptionManager(context);
        Class<?> alarms = type("ExactAlarmAccess");

        check(rows(pm, POWER).equals(List.of(BATTERY + "\tdenied")),
                "An app asking to ignore battery optimizations has the switch, off: " + rows(pm, POWER));
        check(rows(pm, PLAIN).isEmpty(), "An app that does not ask has no switch");
        rejects(IllegalArgumentException.class, () -> setAccess(pm, PLAIN, BATTERY, true));
        check(!exemptions.isAllowListed(POWER, true) && !exemptions.isAllowListed(POWER, false),
                "Battery optimization applies until the user turns it off");
        check(idle.getUserPowerWhitelist().length == 0 && idle.getAppIdWhitelist().length == 0,
                "The user allowlist starts empty");
        check(!(Boolean)invokeStatic(alarms, "canSchedule", pm, power),
                "A target-36 app without exact-alarm permission cannot schedule exact alarms");

        check(setAccess(pm, POWER, BATTERY, true).equals(BATTERY + "\tallowed"), "Allowing answers the new state");
        check(exemptions.isAllowListed(POWER, true) && exemptions.isAllowListed(POWER, false),
                "isIgnoringBatteryOptimizations reads the user's choice through the real manager");
        check(!exemptions.isAllowListed(PLAIN, true), "Only the chosen app is exempt");
        check(List.of(idle.getUserPowerWhitelist()).equals(List.of(POWER))
                && List.of(idle.getFullPowerWhitelist()).equals(List.of(POWER))
                && List.of(idle.getFullPowerWhitelistExceptIdle()).equals(List.of(POWER))
                && idle.getSystemPowerWhitelist().length == 0, "The user and full allowlists name the app");
        int appId = UserHandle.getAppId(POWER_UID);
        check(idle.getAppIdWhitelist().length == 1 && idle.getAppIdWhitelist()[0] == appId
                && idle.getAppIdUserWhitelist()[0] == appId && idle.getAppIdWhitelistExceptIdle()[0] == appId
                && idle.getAppIdTempWhitelist().length == 0, "The app id arrays hold the app's id");
        check((Boolean)invokeStatic(alarms, "canSchedule", pm, power),
                "An allowlisted app is exempt from the exact-alarm permission (AOSP isAppOnWhitelist)");
        check(!(Boolean)invokeStatic(alarms, "canSchedule", pm, plain), "Another app is not exempt");
        check(rows(pm, POWER).equals(List.of(BATTERY + "\tallowed")), "The Control Center reads the choice back");

        // Apps still cannot administer the allowlist (DEVICE_POWER).
        rejects(SecurityException.class, () -> idle.addPowerSaveWhitelistApp(PLAIN));
        rejects(SecurityException.class, () -> idle.removePowerSaveWhitelistApp(POWER));
        check(!exemptions.isAllowListed(PLAIN, true) && exemptions.isAllowListed(POWER, true),
                "Refused administration changed nothing");

        // A replaced installation cannot be written; the current one keeps its choice.
        ApkPackage replaced = pkg(POWER, POWER_UID, (byte)21, Manifest.permission.REQUEST_IGNORE_BATTERY_OPTIMIZATIONS);
        check(!(Boolean)call(allowlist, "set", CHOICE, replaced, false), "An obsolete package generation cannot write");
        check(exemptions.isAllowListed(POWER, true), "The refused write left the choice alone");
        check(!(Boolean)call(allowlist, "contains", MEMBER, replaced), "An unpublished generation is not a member");

        check(setAccess(pm, POWER, BATTERY, false).equals(BATTERY + "\tdenied"), "Denying answers the new state");
        check(!exemptions.isAllowListed(POWER, true) && idle.getUserPowerWhitelist().length == 0
                && idle.getAppIdWhitelist().length == 0, "Battery optimization applies again");
        check(!(Boolean)invokeStatic(alarms, "canSchedule", pm, power), "The exact-alarm exemption ends with it");

        // An uninstall revokes the choice with the package's other capabilities, before
        // the removal commits: a failed removal keeps less, never more.
        check(setAccess(pm, POWER, BATTERY, true).equals(BATTERY + "\tallowed"), "Allowed again before the uninstall");
        call(pm, "revokePackageCapabilities", new Class<?>[]{String.class}, POWER);
        check(!exemptions.isAllowListed(POWER, true) && idle.getUserPowerWhitelist().length == 0
                && rows(pm, POWER).equals(List.of(BATTERY + "\tdenied")),
                "The uninstall's capability revocation drops the user's choice");
        Object store = get(allowlist, "mStore");
        check(((java.util.Map<?, ?>)call(store, "snapshot", new Class<?>[0])).isEmpty(),
                "No row of the uninstalled installation is kept");

        // Durable, and bound to the installation: a reinstall (a new owner) starts without it.
        Path directory = Files.createTempDirectory("gesher-power-allowlist-");
        Path file = directory.resolve("power-allowlist");
        try {
            Class<?>[] signature = {PackageManagerService.class, Path.class};
            Object durable = make(type("PowerAllowlist"), signature, pm, file);
            check((Boolean)call(durable, "set", CHOICE, power, true), "A durable allowlist accepts the user's choice");
            Object reopened = make(type("PowerAllowlist"), signature, pm, file);
            check((Boolean)call(reopened, "contains", MEMBER, power), "The choice survives a restart");
            Object enabledStore = get(power, "mEnabledStore");
            String owner = (String)call(power, "enabledStateOwner", new Class<?>[0]);
            Method attach = ApkPackage.class.getDeclaredMethod("attachEnabledState", type("PackageEnabledStore"), String.class);
            attach.setAccessible(true);
            attach.invoke(power, enabledStore, UUID.randomUUID().toString());
            try {
                check(!(Boolean)call(reopened, "contains", MEMBER, power), "Another installation does not inherit the choice");
            } finally {
                attach.invoke(power, enabledStore, owner);
            }
            check((Boolean)call(reopened, "contains", MEMBER, power), "The original installation still has it");
        } finally {
            File[] leftovers = directory.toFile().listFiles();
            if (leftovers != null) for (File leftover : leftovers) leftover.delete();
            directory.toFile().delete();
        }
        return checks;
    }

    public static void main(String[] args) throws Exception {
        System.out.println("BatteryOptimizationAccessTest all passed: " + run() + " checks");
    }
}
