/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.app;

import android.system.ErrnoException;
import android.system.Os;
import android.system.StructStat;
import com.gesher.server.Device;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.channels.OverlappingFileLockException;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HashMap;
import java.util.Map;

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
 * <li>A writable source is never modified. Its bytes are published under the name
 * {@code <SHA-256 of the bytes copied>.apk}, atomically and read-only, and that copy is
 * reused by every later launch of the same content, so its compiled code and profile
 * survive. The digest is computed while copying, so the name always describes the file's
 * content at publication; an existing copy is trusted only after its content is hashed.
 * </ul>
 *
 * <p>The read-only state is the host's file attribute, checked when a file is opened. It
 * stops the runtime and programs that honour it from writing the file. It is not a
 * security boundary: every process of the Windows user, including the apps Gesher runs,
 * can clear the attribute and rewrite installed code, the install digests recorded for it
 * and the content-named copies kept here. The digests detect accidental damage; they do
 * not authenticate anything.
 *
 * <p>Every launch that stages a writable source (also when it reuses a copy) removes the
 * copies no live process uses. A launch holds a shared lock on {@code <name>.apk.lock}
 * for the life of its process (the operating system releases it when the process dies);
 * a copy is removed only by a process that can take that lock exclusively. This process
 * keeps one channel per leased lock file and never opens another on it: the host's
 * record locks belong to the process, and closing any descriptor of the file would drop
 * every lock the process holds on it. An empty lock file whose copy is gone is removed once
 * it is an hour old, under an exclusive lock.
 */
public final class ApkCode {
    private static final String ROOT_NAME = "standalone-code";
    /** An unfinished publication older than this belongs to a process that died. */
    private static final long STALE_TEMPORARY_MS = 60L * 60L * 1000L;
    /** Shared locks held until the process exits, by copy name; keeps leased copies out of the sweep. */
    private static final Map<String, FileChannel> LEASED = new HashMap<>();
    private static final Map<String, FileLock> LEASES = new HashMap<>();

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
        String digest = sha256(source);
        File target = leaseAndLocate(root, digest);
        if (!trusted(target, digest)) {
            target = publish(root, source);
        }
        sweep(root);
        return target;
    }

    /** Leases {@code <digest>.apk} before anything is checked or used, so a sweep cannot remove it. */
    private static File leaseAndLocate(Path root, String digest) throws IOException {
        String name = digest + ".apk";
        lease(root, name);
        return root.resolve(name).toFile();
    }

    private static boolean trusted(File target, String digest) throws IOException {
        return target.isFile() && !target.canWrite() && sha256(target).equals(digest);
    }

    private static synchronized void lease(Path root, String name) throws IOException {
        if (LEASED.containsKey(name)) return;
        Path lockPath = root.resolve(name + ".lock");
        // A sweep may delete an empty lock file it locked exclusively, and a later open may
        // create a new one at the path. Reopen the path on every attempt and, once the lock is
        // held, require the path to still name the file the descriptor has open, so the lease
        // is on the file a later sweep will find, not on one that was just removed.
        for (int attempt = 0; attempt < 200; attempt++) {
            RandomAccessFile file = new RandomAccessFile(lockPath.toFile(), "rw");
            FileChannel channel = file.getChannel();
            try {
                FileLock lease = channel.tryLock(0, Long.MAX_VALUE, true);
                if (lease != null && namesOpenedFile(file.getFD(), lockPath)) {
                    LEASED.put(name, channel);
                    LEASES.put(name, lease);
                    return;
                }
            } catch (IOException | RuntimeException failure) {
                channel.close();
                throw failure;
            }
            channel.close();
            sleep(25);
        }
        throw new IOException("APK snapshot is being removed: " + name);
    }

    /**
     * Whether {@code path} names the file {@code fd} has open: the identity of the open
     * descriptor (fstat) against the file the path names now (lstat), so a file removed and
     * created again at the path is told apart from the one opened. A path that names nothing
     * (or a link) is not the opened file.
     */
    public static boolean namesOpenedFile(FileDescriptor fd, Path path) {
        try {
            StructStat opened = Os.fstat(fd);
            StructStat named = Os.lstat(path.toString());
            return opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
        } catch (ErrnoException missing) {
            return false;
        }
    }

    /** Copies the source (hashing the bytes copied) and publishes it under that digest. */
    private static File publish(Path root, File source) throws IOException {
        Path temporary = Files.createTempFile(root, ".publishing-", ".tmp");
        try {
            String digest = copy(source, temporary.toFile(), true, true);
            // A source rewritten since it was hashed is published as what was copied.
            File target = leaseAndLocate(root, digest);
            // Also when the digest is the expected one: another process may have published
            // the same copy since the first check, and deleting it would break that process.
            if (trusted(target, digest)) {
                return target;
            }
            if (target.exists()) {
                // Not trusted: damaged, writable or a different length. FAT and exFAT also
                // cannot rename onto a read-only file, so the old copy goes first.
                Files.deleteIfExists(target.toPath());
            }
            try {
                try {
                    Files.move(temporary, target.toPath(), StandardCopyOption.ATOMIC_MOVE);
                } catch (AtomicMoveNotSupportedException unsupported) {
                    Files.move(temporary, target.toPath());
                }
            } catch (IOException raced) {
                // A concurrent launch published the same content first; use its copy.
                if (!trusted(target, digest)) throw raced;
            }
            return target;
        } finally {
            Files.deleteIfExists(temporary);
        }
    }

    /** Removes unleased copies and abandoned unfinished publications. */
    private static synchronized void sweep(Path root) {
        long now = System.currentTimeMillis();
        try (DirectoryStream<Path> entries = Files.newDirectoryStream(root)) {
            for (Path entry : entries) {
                String name = entry.getFileName().toString();
                try {
                    if (name.endsWith(".apk") && !LEASED.containsKey(name)) {
                        removeIfUnused(root, entry, name);
                    } else if (name.endsWith(".apk.lock")
                            && !LEASED.containsKey(copyOf(name))
                            && !Files.exists(root.resolve(copyOf(name)), LinkOption.NOFOLLOW_LINKS)
                            && now - entry.toFile().lastModified() > STALE_TEMPORARY_MS) {
                        removeStaleLock(root, entry, copyOf(name));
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

    /** The copy a lock file named {@code <digest>.apk.lock} belongs to. */
    private static String copyOf(String lockName) {
        return lockName.substring(0, lockName.length() - ".lock".length());
    }

    /** An old empty lock file whose copy is gone, removed only while no process holds a lease. */
    private static void removeStaleLock(Path root, Path lock, String copyName) throws IOException {
        try (FileChannel channel = FileChannel.open(lock, StandardOpenOption.READ, StandardOpenOption.WRITE)) {
            FileLock exclusive;
            try {
                exclusive = channel.tryLock(0, Long.MAX_VALUE, false);
            } catch (OverlappingFileLockException unexpected) {
                return;
            }
            if (exclusive == null) return;
            try {
                if (!Files.exists(root.resolve(copyName), LinkOption.NOFOLLOW_LINKS)) {
                    Files.deleteIfExists(lock);
                }
            } finally {
                exclusive.release();
            }
        }
    }

    /** Only for a name this process does not lease: a channel opened here holds no lock of ours. */
    private static void removeIfUnused(Path root, Path copy, String name) throws IOException {
        try (FileChannel channel = FileChannel.open(root.resolve(name + ".lock"),
                StandardOpenOption.CREATE, StandardOpenOption.READ, StandardOpenOption.WRITE)) {
            FileLock exclusive;
            try {
                exclusive = channel.tryLock(0, Long.MAX_VALUE, false);
            } catch (OverlappingFileLockException unexpected) {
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
        MessageDigest digest = digest();
        byte[] buffer = new byte[64 * 1024];
        try (FileInputStream in = new FileInputStream(file)) {
            for (int n; (n = in.read(buffer)) > 0;) {
                digest.update(buffer, 0, n);
            }
        }
        return hex(digest);
    }

    private static MessageDigest digest() throws IOException {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException impossible) {
            throw new IOException(impossible);
        }
    }

    private static String hex(MessageDigest digest) {
        StringBuilder hex = new StringBuilder();
        for (byte b : digest.digest()) hex.append(String.format("%02x", b));
        return hex.toString();
    }

    /** Copies {@code from} to {@code to} and returns the SHA-256 of the bytes copied. */
    public static String copy(File from, File to, boolean sync, boolean readOnly) throws IOException {
        MessageDigest digest = digest();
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
                digest.update(buffer, 0, n);
            }
            if (sync) out.getFD().sync();
        }
        return hex(digest);
    }
}
