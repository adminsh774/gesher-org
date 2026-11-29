/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import dalvik.system.DexClassLoader;
import dalvik.system.InMemoryDexClassLoader;
import java.io.File;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;

/**
 * The real ART read-only dynamic-code rule on Windows (patches/art/0810): arguments are the
 * target SDK, the raw DEX file to load (this test's own DEX) and a scratch directory.
 * Target 34 and later get Android's SecurityException for a writable file; target 33 loads
 * it; a read-only file loads on both; in-memory loaders never depend on a file.
 */
public final class DynamicCodeAdmissionTest {
    private static final String NAME = "gesher.services.DynamicCodeAdmissionTest";
    private static int checks;

    private static void check(boolean value, String reason) {
        if (!value) throw new AssertionError(reason);
        checks++;
    }

    private static Throwable securityCause(Throwable failure) {
        for (Throwable t = failure; t != null; t = t.getCause()) {
            if (t instanceof SecurityException) return t;
        }
        return null;
    }

    private static Class<?> load(String path, File optimized, ClassLoader parent) throws Throwable {
        DexClassLoader loader = new DexClassLoader(path, optimized.getPath(), null, parent);
        Class<?> loaded = loader.loadClass(NAME);
        check(loaded.getClassLoader() == loader, "Class did not come from the new loader");
        check(loaded != DynamicCodeAdmissionTest.class, "Class identity was shared with the app loader");
        return loaded;
    }

    public static void main(String[] args) throws Throwable {
        int target = Integer.parseInt(args[0]);
        Class<?> vmRuntime = Class.forName("dalvik.system.VMRuntime");
        Object runtime = vmRuntime.getMethod("getRuntime").invoke(null);
        Method setTarget = vmRuntime.getMethod("setTargetSdkVersion", int.class);
        setTarget.invoke(runtime, target);

        File source = new File(args[1]);
        File work = new File(args[2]);
        check(work.isDirectory() || work.mkdirs(), "Cannot create " + work);
        File writable = new File(work, "writable-" + target + ".dex");
        File readOnly = new File(work, "readonly-" + target + ".dex");
        File optimized = new File(work, "odex-" + target);
        check(optimized.isDirectory() || optimized.mkdirs(), "Cannot create " + optimized);
        Files.copy(source.toPath(), writable.toPath(), StandardCopyOption.REPLACE_EXISTING);
        Files.copy(source.toPath(), readOnly.toPath(), StandardCopyOption.REPLACE_EXISTING);
        check(writable.setWritable(true) && writable.canWrite(), "Fixture is not writable");
        check(readOnly.setReadOnly() && !readOnly.canWrite(), "Fixture is not read-only");
        ClassLoader parent = ClassLoader.getSystemClassLoader().getParent();

        // A read-only file loads whatever the target is.
        load(readOnly.getPath(), optimized, parent);

        if (target >= 34) {
            Throwable failure = null;
            try {
                load(writable.getPath(), optimized, parent);
            } catch (Throwable t) {
                failure = securityCause(t);
                if (failure == null) throw t;
            }
            check(failure != null, "Target " + target + " loaded a writable DEX file");
            String expected = "Writable dex file '" + writable.getPath() + "' is not allowed.";
            check(expected.equals(failure.getMessage()),
                    "Unexpected exception text: " + failure.getMessage() + " (expected " + expected + ")");
            System.out.println("DynamicCodeAdmissionTest: target " + target + " rejected: " + failure.getMessage());
        } else {
            load(writable.getPath(), optimized, parent);
            System.out.println("DynamicCodeAdmissionTest: target " + target + " loaded the writable file");
        }

        // In-memory code has no file to be writable, so the target does not matter.
        byte[] bytes = Files.readAllBytes(writable.toPath());
        Class<?> memory = new InMemoryDexClassLoader(ByteBuffer.wrap(bytes), parent).loadClass(NAME);
        check(memory != DynamicCodeAdmissionTest.class, "In-memory class shared the app identity");
        System.out.println("DynamicCodeAdmissionTest all passed: target " + target + ", " + checks + " checks");
    }
}
