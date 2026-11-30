/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.content.pm.ApplicationInfo;
import android.content.pm.IPackageManager;
import android.os.IBinder;
import android.os.Process;
import android.os.ServiceManager;
import com.android.internal.appwidget.IAppWidgetService;
import com.gesher.app.Main;
import com.gesher.server.Device;
import java.util.Properties;

/**
 * The test operator's "appwidget grantbind" (AOSP's cmds/appwidget): through the running
 * device's real appwidget Binder, as the system, record that the user allowed PACKAGE to
 * bind widgets. Ordinary apps get this only from the user's answer in Gesher Widgets.
 *
 *   WidgetBindGrantSetup PACKAGE
 */
public final class WidgetBindGrantSetup {
    private static void require(boolean value, String why) { if (!value) throw new AssertionError(why); }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) throw new IllegalArgumentException("PACKAGE required");
        Properties state = Device.read(Device.stateFile());
        String device = state == null ? null : state.getProperty(Device.STATE_DEVICE);
        require(device != null && device.matches("gesher-[A-Za-z0-9-]+"), "Real fixture device is unavailable");
        android.system.Os.setenv("GESHER_BINDER", device, true);
        String root = System.getenv("ANDROID_ROOT");
        Main.bootstrap("fixture-widget-grant", root + "/build.prop", root + "/framework/framework-res.apk");
        if (Process.myUid() != Process.SYSTEM_UID) throw new SecurityException("Widget grant operator requires system UID");
        require(Device.alive(state, Device.SYSTEM_SERVER) && Device.alive(state, Device.BINDERD), "Real fixture device generation is stale");
        IBinder packageBinder = ServiceManager.getService("package");
        IBinder widgetBinder = ServiceManager.getService("appwidget");
        require(packageBinder != null && widgetBinder != null
                && widgetBinder.getClass().getName().equals("android.os.BinderProxy"), "Actual remote appwidget service required");
        ApplicationInfo installed = IPackageManager.Stub.asInterface(packageBinder).getApplicationInfo(args[0], 0, 0);
        require(installed != null, "Widget host fixture is not installed");
        IAppWidgetService widgets = IAppWidgetService.Stub.asInterface(widgetBinder);
        require(!widgets.hasBindAppWidgetPermission(args[0], 0), "Widget host fixture was already allowed");
        widgets.setBindAppWidgetPermission(args[0], 0, true);
        require(widgets.hasBindAppWidgetPermission(args[0], 0), "Live bind grant readback failed");
        System.out.println("WidgetBindGrantSetup live bind grant package " + args[0] + " uid " + installed.uid);
    }
}
