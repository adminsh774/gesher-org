/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app;

import android.app.WindowConfiguration;
import android.content.res.Configuration;
import android.graphics.Rect;
import android.os.LocaleList;
import android.view.Display;
import android.view.DisplayInfo;
import android.view.Surface;

/**
 * The device the app sees: one display, a phone-sized portrait screen, Windows' locales.
 * The display stand-in reports it, and the process configuration is derived from it, as
 * system_server derives it from DisplayManagerService and the window manager.
 *
 * <p>The display is 400x800 at 160 dpi (a phone's 400x800 dp, one pixel a dp, as a window
 * on a desktop at 100% scaling) unless the Java system property
 * {@code gesher.display} or the environment variable {@code GESHER_DISPLAY} says otherwise
 * ({@code WIDTHxHEIGHT} or {@code WIDTHxHEIGHT@DPI}, pixels), or {@link #set} changes it
 * before anything reads it (gesher-app's {@code --display}). An app window shown on the
 * desktop is this size (com.gesher.app.window.WindowSession).
 */
public final class DeviceProfile {
    public static int WIDTH = 400;
    public static int HEIGHT = 800;
    public static int DENSITY_DPI = 160;
    /**
     * Only when Windows reports no refresh rate at all for the monitor: a documented
     * application-visible fallback (docs/decisions/0032-native-libs-native-activity.md).
     */
    public static final float REFRESH_RATE = 60f;
    private static volatile boolean sDisplayTiming;

    private static native long nativeRefreshPeriodFor(int windowsProcessId);
    private static native long nativeWaitDisplayChange(long seenGeneration, int timeoutMillis);

    private static boolean loadDisplayTiming() {
        if (sDisplayTiming) return true;
        try {
            System.loadLibrary("gesher_display");
            sDisplayTiming = true;
        } catch (UnsatisfiedLinkError notGesher) {
            // A runtime without Gesher's display timing (host fixtures).
        }
        return sDisplayTiming;
    }

    /**
     * The refresh rate of the monitor showing the window of the process this display
     * is described for, as Windows reports it, fractional rates included: the same
     * source as that process's AChoreographer vsync (compat/bionic/display_timing.cc).
     * In the system server it is the calling app process (a Binder caller's pid is its
     * Windows process id); in an app process, its own window.
     */
    public static float refreshRate() {
        return refreshRateFor(android.os.Binder.getCallingPid());
    }

    /** The refresh rate of the monitor showing a process's window (a Windows process id). */
    public static float refreshRateFor(int windowsProcessId) {
        if (loadDisplayTiming()) {
            long period = nativeRefreshPeriodFor(windowsProcessId);
            if (period > 0) return (float) (1e9 / period);
        }
        return REFRESH_RATE;
    }

    /**
     * Blocks until the refresh rate shown to some process's window may have changed
     * (a window moved to another monitor, a mode change) or the timeout; returns the
     * new generation. -1 without Gesher's display timing.
     */
    public static long waitDisplayChange(long seenGeneration, int timeoutMillis) {
        if (!loadDisplayTiming()) return -1;
        return nativeWaitDisplayChange(seenGeneration, timeoutMillis);
    }


    static {
        String spec = System.getProperty("gesher.display");
        if (spec == null || spec.isEmpty()) spec = System.getenv("GESHER_DISPLAY");
        if (spec != null && !spec.isEmpty()) {
            parseAndSet(spec);
        }
    }

    private DeviceProfile() {
    }

    /** Sets the display: before the process configuration or the display is first read. */
    public static void set(int width, int height, int densityDpi) {
        if (width < 1 || height < 1 || densityDpi < 1) {
            throw new IllegalArgumentException("bad display " + width + "x" + height + "@"
                    + densityDpi);
        }
        WIDTH = width;
        HEIGHT = height;
        DENSITY_DPI = densityDpi;
    }

    /** {@link #set} from {@code WIDTHxHEIGHT[@DPI]} (the density stays when not given). */
    public static void parseAndSet(String spec) {
        try {
            String size = spec;
            int dpi = DENSITY_DPI;
            int at = spec.indexOf('@');
            if (at >= 0) {
                size = spec.substring(0, at);
                dpi = Integer.parseInt(spec.substring(at + 1).trim());
            }
            int x = size.toLowerCase().indexOf('x');
            set(Integer.parseInt(size.substring(0, x).trim()),
                    Integer.parseInt(size.substring(x + 1).trim()), dpi);
        } catch (RuntimeException e) {
            throw new IllegalArgumentException("display spec '" + spec
                    + "' is not WIDTHxHEIGHT[@DPI]", e);
        }
    }

    /** A description: {@code 1080x2400@420}. */
    public static String describe() {
        return WIDTH + "x" + HEIGHT + "@" + DENSITY_DPI;
    }

    public static int widthDp() {
        return WIDTH * 160 / DENSITY_DPI;
    }

    public static int heightDp() {
        return HEIGHT * 160 / DENSITY_DPI;
    }

    /** The default display, as DisplayManagerService would describe it. */
    public static DisplayInfo displayInfo() {
        DisplayInfo di = new DisplayInfo();
        di.displayId = Display.DEFAULT_DISPLAY;
        di.layerStack = 0;
        di.type = Display.TYPE_INTERNAL;
        di.name = "Gesher headless display";
        di.uniqueId = "local:0";
        di.appWidth = WIDTH;
        di.appHeight = HEIGHT;
        di.logicalWidth = WIDTH;
        di.logicalHeight = HEIGHT;
        di.smallestNominalAppWidth = WIDTH;
        di.smallestNominalAppHeight = WIDTH;
        di.largestNominalAppWidth = HEIGHT;
        di.largestNominalAppHeight = HEIGHT;
        di.rotation = Surface.ROTATION_0;
        di.installOrientation = Surface.ROTATION_0;
        float rate = refreshRate();
        Display.Mode mode = new Display.Mode(1, WIDTH, HEIGHT, rate);
        di.modeId = mode.getModeId();
        di.defaultModeId = mode.getModeId();
        di.supportedModes = new Display.Mode[] {mode};
        di.appsSupportedModes = new Display.Mode[] {mode};
        di.renderFrameRate = rate;
        di.supportedRefreshRates = new float[] {rate};
        di.logicalDensityDpi = DENSITY_DPI;
        di.physicalXDpi = DENSITY_DPI;
        di.physicalYDpi = DENSITY_DPI;
        di.presentationDeadlineNanos = (long) (1_000_000_000L / rate);
        di.state = Display.STATE_ON;
        di.committedState = Display.STATE_ON;
        di.brightnessMinimum = 0f;
        di.brightnessMaximum = 1f;
        di.brightnessDefault = 0.5f;
        di.brightnessDim = 0.05f;
        return di;
    }

    /** The process configuration, as ActivityThread gets it in bindApplication. */
    public static Configuration configuration() {
        Configuration c = new Configuration();
        c.setToDefaults();
        // Windows' languages (or $GESHER_LOCALES): com.gesher.app.locale.SystemLocale.
        LocaleList locales = com.gesher.app.locale.SystemLocale.locales();
        c.setLocales(locales);
        c.densityDpi = DENSITY_DPI;
        c.screenWidthDp = widthDp();
        c.screenHeightDp = heightDp();
        c.smallestScreenWidthDp = Math.min(widthDp(), heightDp());
        // The display's natural orientation (a landscape display: GESHER_DISPLAY 800x400).
        c.orientation = WIDTH > HEIGHT ? Configuration.ORIENTATION_LANDSCAPE
                : Configuration.ORIENTATION_PORTRAIT;
        c.screenLayout = Configuration.SCREENLAYOUT_SIZE_NORMAL
                | Configuration.SCREENLAYOUT_LONG_YES
                | Configuration.SCREENLAYOUT_LAYOUTDIR_LTR
                | Configuration.SCREENLAYOUT_ROUND_NO;
        c.setLayoutDirection(locales.get(0));  // right to left for Hebrew, Arabic...
        c.uiMode = Configuration.UI_MODE_TYPE_NORMAL | com.gesher.server.UiModeManagerService.getUiModeNight();
        c.touchscreen = Configuration.TOUCHSCREEN_FINGER;
        c.keyboard = Configuration.KEYBOARD_NOKEYS;
        c.keyboardHidden = Configuration.KEYBOARDHIDDEN_YES;
        c.hardKeyboardHidden = Configuration.HARDKEYBOARDHIDDEN_YES;
        c.navigation = Configuration.NAVIGATION_NONAV;
        c.navigationHidden = Configuration.NAVIGATIONHIDDEN_YES;
        c.colorMode = Configuration.COLOR_MODE_WIDE_COLOR_GAMUT_NO
                | Configuration.COLOR_MODE_HDR_NO;
        Rect bounds = new Rect(0, 0, WIDTH, HEIGHT);
        c.windowConfiguration.setBounds(bounds);
        c.windowConfiguration.setAppBounds(bounds);
        c.windowConfiguration.setMaxBounds(bounds);
        c.windowConfiguration.setWindowingMode(WindowConfiguration.WINDOWING_MODE_FULLSCREEN);
        c.windowConfiguration.setRotation(Surface.ROTATION_0);
        return c;
    }
}
