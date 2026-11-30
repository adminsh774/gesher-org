/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import dalvik.system.DexClassLoader;
import dalvik.system.DexFile;
import dalvik.system.InMemoryDexClassLoader;
import dalvik.system.PathClassLoader;
import java.io.File;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;

/**
 * The real ART read-only dynamic-code rule on Windows (patches/art/0810): arguments are the
 * target SDK, the raw DEX file to load (this test's own DEX) and a scratch directory.
 * Target 34 and later get Android's SecurityException for a writable file; target 33 loads
 * it; a read-only file loads on both; in-memory loaders never depend on a file. The runtime's
 * own boot class path jars, plain writable files in Gesher's install directory, are its
 * read-only system image (patches/art/0812, issue 769): they reopen at every target, while a
 * writable copy of one in app storage is still refused.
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

        // The runtime's boot jars reopen by path at every target, as HiddenApiBypass does:
        // new PathClassLoader(System.getProperty("java.boot.class.path"), null).
        String bootPath = System.getProperty("java.boot.class.path");
        check(bootPath != null && !bootPath.isEmpty(), "No java.boot.class.path");
        String[] bootJars = bootPath.split(":");
        int writableBootJars = 0;
        for (String jar : bootJars) {
            if (new File(jar).canWrite()) writableBootJars++;
            DexFile dex = new DexFile(jar);
            try {
                check(dex.entries().hasMoreElements(), "Boot jar has no classes: " + jar);
            } finally {
                dex.close();
            }
        }
        // Otherwise the exemption would not be exercised: Gesher installs them writable.
        check(writableBootJars > 0, "Every boot jar is read-only; the fixture must keep them writable");
        PathClassLoader bootLoader = new PathClassLoader(bootPath, null);
        check(bootLoader.loadClass("java.lang.String") == String.class, "Boot class identity changed");
        System.out.println("DynamicCodeAdmissionTest: target " + target + " reopened " + bootJars.length
                + " boot jars (" + writableBootJars + " writable) through a new PathClassLoader");

        // The exemption is the runtime's files, not their name or bytes: a writable copy of a
        // boot jar in app storage is app code like any other.
        File bootJar = new File(bootJars[0]);
        File bootCopy = new File(work, "boot-" + target + "/" + bootJar.getName());
        check(bootCopy.getParentFile().isDirectory() || bootCopy.getParentFile().mkdirs(), "Cannot create " + bootCopy);
        Files.copy(bootJar.toPath(), bootCopy.toPath(), StandardCopyOption.REPLACE_EXISTING);
        check(bootCopy.setWritable(true) && bootCopy.canWrite(), "Boot copy is not writable");
        Throwable copyFailure = null;
        try {
            new PathClassLoader(bootCopy.getPath(), null);
        } catch (Throwable t) {
            copyFailure = securityCause(t);
            if (copyFailure == null) throw t;
        }
        if (target >= 34) {
            check(copyFailure != null, "Target " + target + " loaded a writable copy of a boot jar");
            System.out.println("DynamicCodeAdmissionTest: target " + target + " rejected the writable boot jar copy");
        } else {
            check(copyFailure == null, "Target " + target + " refused a writable copy of a boot jar");
        }

        // In-memory code has no file to be writable, so the target does not matter.
        byte[] bytes = Files.readAllBytes(writable.toPath());
        Class<?> memory = new InMemoryDexClassLoader(ByteBuffer.wrap(bytes), parent).loadClass(NAME);
        check(memory != DynamicCodeAdmissionTest.class, "In-memory class shared the app identity");
        System.out.println("DynamicCodeAdmissionTest all passed: target " + target + ", " + checks + " checks");
    }
}
