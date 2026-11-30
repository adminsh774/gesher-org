/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.File;

/**
 * Gesher Widgets ({@code gesher-widgets.apk} next to dalvikvm.exe, app/gesher-widgets;
 * docs/app-widgets.md, ADR 0098): the device's App Widget host, a desktop window of its own
 * where the user places widgets, and the screens that confirm a bind request
 * (ACTION_APPWIDGET_BIND) and a pin request (ACTION_CONFIRM_PIN_APPWIDGET). The persistent
 * device installs (or updates) it at every start, and {@link AppWidgetService} gives that
 * installation, and only it, the widget permissions a phone's launcher holds.
 */
final class WidgetHostApp {
    private WidgetHostApp() {
    }

    static void sync(Installer installer, PackageManagerService pm, AppWidgetService widgets) {
        if (widgets == null) return;
        try {
            String exe = Zygote.exePath();
            String dir = exe.substring(0, exe.lastIndexOf('\\') + 1);
            // Drive-less, with '/', as the launcher hands APK paths over.
            String apk = (dir + "gesher-widgets.apk").replace('\\', '/').replaceFirst("^[A-Za-z]:", "");
            if (!new File(apk).isFile()) {
                SystemServer.log("widget host: no gesher-widgets.apk, none installed");
                return;
            }
            String[] r = installer.install(apk);
            ApkPackage installed = pm.get(AppWidgetService.HOST_PACKAGE);
            if (installed == null || !AppWidgetService.HOST_PACKAGE.equals(r[0])) {
                SystemServer.log("widget host: " + AppWidgetService.HOST_PACKAGE + " not installed");
                return;
            }
            widgets.trustBuiltInHost(installed);
            SystemServer.log("widget host: " + AppWidgetService.HOST_PACKAGE + " " + r[1]);
            // As every install: its Start menu shortcut ("Gesher Widgets") and windows' icon.
            PackageInstallerService.WINDOWS_SHELL.installed(r[0], r[2], !"unchanged".equals(r[1]));
        } catch (Throwable t) {
            SystemServer.log("widget host: " + t);
        }
    }
}
