/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.app;

import android.system.ErrnoException;
import android.system.Os;
import com.gesher.server.Device;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.channels.OverlappingFileLockException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.List;

/**
 * Chooses the code file a standalone APK launch runs from.
 *
 * <p>Android refuses to load writable DEX files for apps targeting API 34 and later, so
 * the code an app runs from must not be writable. What this class guarantees is limited:
 *
 * <ul>
 * <li>A source that is not writable (on Windows: its read-only attribute is set, as the
 * installer publishes installed code) is used in place, with its own path. Its oat file,
 * app image and JIT profile are keyed by that path.
 * <li>A writable source is never modified. Its bytes are published once, under the name
 * {@code <SHA-256 of the content>.apk}, atomically and read-only, and that copy is reused
 * by every later launch of the same content, so its compiled code and profile survive.
 * </ul>
 *
 * <p>The read-only state is the host's file attribute, checked when the file is opened.
 * It stops the runtime and well-behaved programs from writing the file; it is not a
 * defence against the profile's owner, who can clear the attribute, and it does not
 * make a file that already exists under a content name trustworthy (reuse checks the
 * name's file exists, is not writable and has the source's length).
 *
 * <p>Copies that no live process uses are removed when a later launch publishes one.
 * A launch holds a shared lock on {@code <name>.apk.lock} for the life of its process
 * (the operating system releases it when the process dies); a copy is removed only by
 * a process that can take that lock exclusively. Lock files are empty and are kept.
 */
public final class ApkCode {
    private static final String ROOT_NAME = "standalone-code";
    /** An unfinished publication older than this belongs to a process that died. */
    private static final long STALE_TEMPORARY_MS = 60L * 60L * 1000L;
    /** Locks held until the process exits; keeps the leased copies out of the sweep. */
    private static final List<FileLock> LEASES = new ArrayList<>();
    private static final List<FileChannel> LEASE_CHANNELS = new ArrayList<>();

    private ApkCode() { }

    public static File snapshot(String sourcePath) throws IOException {
        File source = new File(sourcePath);
        if (source.isFile() && !source.canWrite()) {
            return source;
        }
        Path root = new File(new File(Device.dataDir()).getCanonicalFile(), ROOT_NAME).toPath();
        Files.createDirectories(root);
        if (!Files.isDirectory(root, LinkOption.NOFOLLOW_LINKS)) {
            throw new IOException("APK snapshot root is not a real directory: " + root);
        }
        String name = sha256(source) + ".apk";
        File target = root.resolve(name).toFile();
        // Lease first, then check: a sweep cannot remove a copy this process leased, and
        // one that removed it before the lease is seen as absent below.
        lease(root, name);
        if (!(target.isFile() && !target.canWrite() && target.length() == source.length())) {
            publish(root, source, target);
        }
        sweep(root, name);
        return target;
    }

    private static synchronized void lease(Path root, String name) throws IOException {
        Path lock = root.resolve(name + ".lock");
        FileChannel channel = FileChannel.open(lock, StandardOpenOption.CREATE,
                StandardOpenOption.READ, StandardOpenOption.WRITE);
        FileLock lease = null;
        try {
            for (int attempt = 0; lease == null && attempt < 200; attempt++) {
                try {
                    lease = channel.tryLock(0, Long.MAX_VALUE, true);
                } catch (OverlappingFileLockException ownProcess) {
                    // This process already leases the copy.
                    channel.close();
                    return;
                }
                if (lease == null) sleep(25);
            }
            if (lease == null) throw new IOException("APK snapshot is being removed: " + name);
        } catch (IOException | RuntimeException failure) {
            channel.close();
            throw failure;
        }
        LEASE_CHANNELS.add(channel);
        LEASES.add(lease);
    }

    private static void publish(Path root, File source, File target) throws IOException {
        Path temporary = Files.createTempFile(root, ".publishing-", ".tmp");
        try {
            copy(source, temporary.toFile(), true, true);
            try {
                Files.move(temporary, target.toPath(), StandardCopyOption.ATOMIC_MOVE);
            } catch (IOException raced) {
                // A concurrent launch published the same content first; use its copy.
                if (!(target.isFile() && !target.canWrite() && target.length() == source.length())) {
                    throw raced;
                }
            }
        } finally {
            Files.deleteIfExists(temporary);
        }
    }

    /** Removes unleased copies and abandoned unfinished publications. */
    private static void sweep(Path root, String keep) {
        long now = System.currentTimeMillis();
        try (DirectoryStream<Path> entries = Files.newDirectoryStream(root)) {
            for (Path entry : entries) {
                String name = entry.getFileName().toString();
                try {
                    if (name.endsWith(".apk") && !name.equals(keep)) {
                        removeIfUnused(root, entry, name);
                    } else if (name.startsWith(".publishing-") && name.endsWith(".tmp")
                            && now - entry.toFile().lastModified() > STALE_TEMPORARY_MS) {
                        Files.deleteIfExists(entry);
                    }
                } catch (IOException | RuntimeException cannotRemoveNow) {
                    // In use or locked: a later launch retries.
                }
            }
        } catch (IOException | RuntimeException unreadable) {
            // Cleanup is best effort and must not stop an app from starting.
        }
    }

    private static void removeIfUnused(Path root, Path copy, String name) throws IOException {
        try (FileChannel channel = FileChannel.open(root.resolve(name + ".lock"),
                StandardOpenOption.CREATE, StandardOpenOption.READ, StandardOpenOption.WRITE)) {
            FileLock exclusive;
            try {
                exclusive = channel.tryLock(0, Long.MAX_VALUE, false);
            } catch (OverlappingFileLockException ownProcess) {
                return;
            }
            if (exclusive == null) return;
            try {
                Files.deleteIfExists(copy);
            } finally {
                exclusive.release();
            }
        }
    }

    private static void sleep(long milliseconds) throws IOException {
        try {
            Thread.sleep(milliseconds);
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            throw new IOException("Interrupted while leasing APK code", interrupted);
        }
    }

    public static String sha256(File file) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException impossible) {
            throw new IOException(impossible);
        }
        byte[] buffer = new byte[64 * 1024];
        try (FileInputStream in = new FileInputStream(file)) {
            for (int n; (n = in.read(buffer)) > 0;) {
                digest.update(buffer, 0, n);
            }
        }
        StringBuilder hex = new StringBuilder();
        for (byte b : digest.digest()) hex.append(String.format("%02x", b));
        return hex.toString();
    }

    public static void copy(File from, File to, boolean sync, boolean readOnly) throws IOException {
        byte[] buffer = new byte[64 * 1024];
        try (FileInputStream in = new FileInputStream(from);
                FileOutputStream out = new FileOutputStream(to)) {
            if (readOnly) {
                // The opened handle can fill the new file while subsequent opens are read-only.
                try {
                    Os.fchmod(out.getFD(), 0444);
                } catch (ErrnoException failure) {
                    throw new IOException("Cannot make staged APK read-only: " + to, failure);
                }
            }
            for (int n; (n = in.read(buffer)) > 0;) {
                out.write(buffer, 0, n);
            }
            if (sync) out.getFD().sync();
        }
    }
}
