/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher;

import java.lang.reflect.Method;

public final class VulkanCoreTest {
    private static native int run(boolean coreOnly);
    private static native int runWithSurface(boolean coreOnly, Object surface);

    private static Object tryCreateSurface(Object[] outTexture) {
        try {
            Class<?> stClass = Class.forName("android.graphics.SurfaceTexture");
            Object texture = stClass.getConstructor(int.class).newInstance(0);
            try {
                Method setSize = stClass.getMethod("setDefaultBufferSize", int.class, int.class);
                setSize.invoke(texture, 64, 64);
            } catch (Throwable ignored) {
            }
            Class<?> surfaceClass = Class.forName("android.view.Surface");
            Object surface = surfaceClass.getConstructor(stClass).newInstance(texture);
            outTexture[0] = texture;
            return surface;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static void releaseQuietly(Object target) {
        if (target == null) return;
        try {
            target.getClass().getMethod("release").invoke(target);
        } catch (Throwable ignored) {
        }
    }

    public static void main(String[] args) {
        if (args.length != 1) throw new IllegalArgumentException("Pass the native fixture path");
        System.load(args[0]);
        Object[] texture = new Object[1];
        Object surface = tryCreateSurface(texture);
        int status;
        try {
            status = surface != null ? runWithSurface(true, surface) : run(true);
        } finally {
            releaseQuietly(surface);
            releaseQuietly(texture[0]);
        }
        if (status != 0) throw new AssertionError("Vulkan core contract failed: " + status);
    }
}
