/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app.window;

import android.hardware.display.DisplayManagerGlobal;
import android.content.res.Configuration;
import android.hardware.display.IDisplayManagerCallback;
import android.os.RemoteCallbackList;
import android.os.RemoteException;
import android.view.Display;
import android.view.DisplayInfo;
import android.view.Surface;

import com.gesher.app.DeviceProfile;

/**
 * The shared default display seen from an Application's DisplayManager. Activities
 * keep their own task configuration, including an explicit rotation of zero.
 * The shared display follows the focused visible task; resizing a task does not
 * change the display's natural dimensions. ADR 0061.
 *
 * <p>Lives in the system server for device mode and in the app for single-process
 * mode. Display listeners are real Binder callbacks, including mask updates and
 * removal when a client dies.
 */
public final class ApplicationDisplay {
    private static final RemoteCallbackList<IDisplayManagerCallback> CALLBACKS =
            new RemoteCallbackList<>();
    private static volatile int sRotation = Surface.ROTATION_0;
    private static long sSequence;
    private static volatile Runnable sConfigurationDispatcher;

    private ApplicationDisplay() {
    }

    /** Before Application code runs, in every client process including headless ones. */
    public static void installClient() {
        // Android 16's display cache invalidation needs ApplicationSharedMemory's
        // native nonce store, which this port does not implement. Read fresh Binder
        // snapshots instead; listeners and held Display objects still see changes.
        DisplayManagerGlobal global = DisplayManagerGlobal.getInstance();
        if (global != null) global.disableLocalDisplayInfoCaches();
    }

    public static DisplayInfo info() {
        DisplayInfo info = DeviceProfile.displayInfo();
        int rotation = sRotation;
        if (rotation == Surface.ROTATION_90 || rotation == Surface.ROTATION_270) {
            info.appWidth = info.logicalWidth = DeviceProfile.HEIGHT;
            info.appHeight = info.logicalHeight = DeviceProfile.WIDTH;
        }
        info.rotation = rotation;
        int small = Math.min(DeviceProfile.WIDTH, DeviceProfile.HEIGHT);
        int large = Math.max(DeviceProfile.WIDTH, DeviceProfile.HEIGHT);
        info.smallestNominalAppWidth = info.smallestNominalAppHeight = small;
        info.largestNominalAppWidth = info.largestNominalAppHeight = large;
        return info;
    }

    /** Application Resources must describe the same shared display as Binder. */
    public static void applyConfiguration(Configuration configuration) {
        int rotation = sRotation;
        configuration.updateFrom(TaskConfiguration.override(TaskConfiguration.display(rotation), rotation));
    }

    /** Installed by the process configuration service after its initialization. */
    public static void installConfigurationDispatcher(Runnable dispatcher) {
        if (dispatcher == null) throw new IllegalArgumentException("configuration dispatcher");
        sConfigurationDispatcher = dispatcher;
    }

    public static void register(IDisplayManagerCallback callback, long mask) {
        if (callback == null) return;
        synchronized (CALLBACKS) {
            CALLBACKS.unregister(callback);
            // The caller's process: its window's monitor decides the rate it is told about.
            int pid = android.os.Binder.getCallingPid();
            CALLBACKS.register(callback, new Listener(mask, pid, DeviceProfile.refreshRateFor(pid)));
            if (!sRefreshWatcher) {
                sRefreshWatcher = true;
                Thread watcher = new Thread(ApplicationDisplay::watchRefreshRate, "Gesher-DisplayRefresh");
                watcher.setDaemon(true);
                watcher.start();
            }
        }
    }

    private static boolean sRefreshWatcher;

    /** A registered listener: its event mask, process, and the rate it last saw. */
    private static final class Listener {
        final long mask;
        final int pid;
        float rate;
        Listener(long mask, int pid, float rate) {
            this.mask = mask; this.pid = pid; this.rate = rate;
        }
    }

    /**
     * The refresh rate is the window's monitor's (DeviceProfile.refreshRate): when a
     * window moves to a monitor with another rate, or a mode changes, listeners hear
     * a display change, as DisplayManagerService reports a mode change. Blocks on
     * Windows' display and window events; it does not poll.
     */
    private static void watchRefreshRate() {
        long seen = DeviceProfile.waitDisplayChange(0, 0);
        if (seen < 0) return;  // no display timing in this runtime
        for (;;) {
            long next = DeviceProfile.waitDisplayChange(seen, 60_000);
            if (next == seen) continue;
            seen = next;
            broadcast();
        }
    }

    /** Tells only the listeners whose own window's rate changed. */
    private static void broadcast() {
        synchronized (CALLBACKS) {
            int count = CALLBACKS.beginBroadcast();
            try {
                for (int i = 0; i < count; i++) {
                    Listener listener = (Listener) CALLBACKS.getBroadcastCookie(i);
                    if ((listener.mask & DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_BASIC_CHANGED) == 0) continue;
                    float rate = DeviceProfile.refreshRateFor(listener.pid);
                    if (rate == listener.rate) continue;
                    listener.rate = rate;
                    try {
                        CALLBACKS.getBroadcastItem(i).onDisplayEvent(Display.DEFAULT_DISPLAY,
                                DisplayManagerGlobal.EVENT_DISPLAY_BASIC_CHANGED);
                    } catch (RemoteException ignored) {
                        // RemoteCallbackList removes the dead process.
                    }
                }
            } finally {
                CALLBACKS.finishBroadcast();
            }
        }
    }

    /** Called outside the activity manager's lock, before focus notifications. */
    public static void update(int rotation) {
        long sequence;
        synchronized (CALLBACKS) {
            sequence = sSequence + 1;
        }
        update(rotation, sequence);
    }

    /** An older focus calculation must not overwrite a newer concurrent one. */
    public static void update(int rotation, long sequence) {
        if (rotation < Surface.ROTATION_0 || rotation > Surface.ROTATION_270) {
            throw new IllegalArgumentException("display rotation " + rotation);
        }
        synchronized (CALLBACKS) {
            if (sequence <= sSequence) return;
            sSequence = sequence;
            if (rotation == sRotation) return;
            sRotation = rotation;
            int count = CALLBACKS.beginBroadcast();
            try {
                for (int i = 0; i < count; i++) {
                    long mask = ((Listener) CALLBACKS.getBroadcastCookie(i)).mask;
                    if ((mask & DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_BASIC_CHANGED) == 0) {
                        continue;
                    }
                    try {
                        CALLBACKS.getBroadcastItem(i).onDisplayEvent(Display.DEFAULT_DISPLAY,
                                DisplayManagerGlobal.EVENT_DISPLAY_BASIC_CHANGED);
                    } catch (RemoteException ignored) {
                        // RemoteCallbackList removes the dead process.
                    }
                }
            } finally {
                CALLBACKS.finishBroadcast();
            }
        }
        // Display.getRealSize/getRealMetrics use their Resources max bounds,
        // not just fresh DisplayInfo. Send the normal process configuration
        // change as well; per-Activity task overrides retain their own shape.
        Runnable dispatcher = sConfigurationDispatcher;
        if (dispatcher != null) dispatcher.run();
    }
}
