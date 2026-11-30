/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import com.gesher.app.ApkCode;
import com.gesher.server.Device;
import java.io.File;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.util.Arrays;

/**
 * The production standalone-launch code selection (ApkCode.snapshot) on real files, with
 * ANDROID_DATA naming a scratch profile: a writable source is staged once, read-only and
 * content-addressed, and reused; a read-only source is kept in place; copies no process
 * leases are swept and a leased one is not.
 */
public final class ApkCodeContractTest {
    private static int checks;

    private static void check(boolean value, String reason) {
        if (!value) throw new AssertionError(reason);
        checks++;
    }

    private static File apk(File directory, String name, String content) throws Exception {
        File file = new File(directory, name);
        Files.write(file.toPath(), content.getBytes(StandardCharsets.UTF_8));
        return file;
    }

    /**
     * The launching process of a cross-process lease check: leases copy A, then stages
     * copy B (whose sweep must not touch A's lock), signals and waits for the other process.
     */
    private static void hold(File flags) throws Exception {
        File sources = new File(flags, "sources");
        check(sources.isDirectory() || sources.mkdirs(), "Cannot create " + sources);
        File a = ApkCode.snapshot(apk(sources, "a.apk", "lease holder A").getPath());
        File orphan = new File(a.getParentFile(), "2".repeat(64) + ".apk");
        Files.write(orphan.toPath(), new byte[] {9});
        File b = ApkCode.snapshot(apk(sources, "b.apk", "lease holder B").getPath());
        check(b.isFile() && !orphan.exists(), "The sweep did not remove an unleased copy");
        Files.write(new File(flags, "swept.flag").toPath(), a.getName().getBytes(StandardCharsets.UTF_8));
        File release = new File(flags, "release.flag");
        for (int i = 0; i < 600 && !release.exists(); i++) Thread.sleep(100);
        check(release.exists(), "The other process never finished");
        check(a.isFile(), "Copy A was removed while this process leased it");
        System.out.println("ApkCodeContractTest lease holder passed: " + checks + " checks");
    }

    /** The other process: it must not be able to take an exclusive lock on the leased copy. */
    private static void probe(File lockFile) throws Exception {
        try (FileChannel channel = FileChannel.open(lockFile.toPath(), StandardOpenOption.CREATE,
                StandardOpenOption.READ, StandardOpenOption.WRITE)) {
            FileLock lock = null;
            try {
                lock = channel.tryLock(0, Long.MAX_VALUE, false);
            } catch (java.nio.channels.OverlappingFileLockException ignored) {
                // Not the case between processes.
            }
            check(lock == null, "The lease was dropped: another process took an exclusive lock");
        }
        System.out.println("ApkCodeContractTest lease probe refused the exclusive lock");
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 2 && args[0].equals("hold")) { hold(new File(args[1])); return; }
        if (args.length == 2 && args[0].equals("probe")) { probe(new File(args[1])); return; }
        File data = new File(Device.dataDir());
        File root = new File(data.getCanonicalFile(), "standalone-code");
        File sources = new File(data, "sources");
        check(sources.isDirectory() || sources.mkdirs(), "Cannot create " + sources);

        // A writable source: staged read-only under its SHA-256, source untouched, reused.
        File writable = apk(sources, "writable.apk", "writable launch code");
        String digest = ApkCode.sha256(writable);
        check(digest.matches("[0-9a-f]{64}"), "Not a SHA-256 digest: " + digest);
        File first = ApkCode.snapshot(writable.getPath());
        check(first.getName().equals(digest + ".apk"), "Copy is not content-addressed: " + first);
        check(first.getParentFile().getCanonicalFile().equals(root), "Copy is outside the snapshot root");
        check(first.isFile() && !first.canWrite(), "Staged copy is writable");
        check(writable.canWrite(), "The writable source's permissions were changed");
        check(Arrays.equals(Files.readAllBytes(first.toPath()), Files.readAllBytes(writable.toPath())),
                "Staged bytes differ from the source");
        long published = first.lastModified();
        Thread.sleep(50);
        File second = ApkCode.snapshot(writable.getPath());
        check(second.equals(first), "A second launch used another path: " + second);
        check(first.lastModified() == published, "A second launch republished the copy");
        File moved = apk(sources, "renamed.apk", "writable launch code");
        check(ApkCode.snapshot(moved.getPath()).equals(first), "The same content got another copy");

        // A content-named copy is trusted only after its content is hashed: a damaged copy
        // of the same length is replaced, and stays read-only.
        byte[] original = Files.readAllBytes(first.toPath());
        check(first.setWritable(true), "Cannot damage the copy");
        byte[] damaged = original.clone();
        damaged[0] ^= 1;
        Files.write(first.toPath(), damaged);
        check(first.setReadOnly(), "Cannot restore the read-only attribute");
        File repaired = ApkCode.snapshot(writable.getPath());
        check(repaired.equals(first) && Arrays.equals(Files.readAllBytes(repaired.toPath()), original),
                "A damaged copy was reused");
        check(!repaired.canWrite(), "The repaired copy is writable");

        // A read-only source is kept in place, with its own path.
        File readOnly = apk(sources, "readonly.apk", "read-only launch code");
        check(readOnly.setReadOnly() && !readOnly.canWrite(), "Fixture is not read-only");
        File kept = ApkCode.snapshot(readOnly.getPath());
        check(kept.getPath().equals(readOnly.getPath()), "A read-only source was copied: " + kept);
        check(new File(root, ApkCode.sha256(readOnly) + ".apk").exists() == false, "A read-only source was staged");

        // Sweeping: an unleased copy goes, a leased copy stays, a stale unfinished
        // publication goes and a fresh one stays.
        File unleased = new File(root, "0".repeat(64) + ".apk");
        Files.write(unleased.toPath(), new byte[] {1});
        File leased = new File(root, "1".repeat(64) + ".apk");
        Files.write(leased.toPath(), new byte[] {2});
        File stale = new File(root, ".publishing-stale.tmp");
        Files.write(stale.toPath(), new byte[] {3});
        check(stale.setLastModified(System.currentTimeMillis() - 2L * 60L * 60L * 1000L), "Cannot age a file");
        File fresh = new File(root, ".publishing-fresh.tmp");
        Files.write(fresh.toPath(), new byte[] {4});
        File staleLock = new File(root, "3".repeat(64) + ".apk.lock");
        Files.write(staleLock.toPath(), new byte[0]);
        check(staleLock.setLastModified(System.currentTimeMillis() - 2L * 60L * 60L * 1000L), "Cannot age a lock");
        File freshLock = new File(root, "4".repeat(64) + ".apk.lock");
        Files.write(freshLock.toPath(), new byte[0]);
        try (FileChannel channel = FileChannel.open(new File(root, leased.getName() + ".lock").toPath(),
                StandardOpenOption.CREATE, StandardOpenOption.READ, StandardOpenOption.WRITE);
                FileLock lease = channel.tryLock(0, Long.MAX_VALUE, true)) {
            check(lease != null, "Cannot hold a lease");
            File other = apk(sources, "other.apk", "another writable launch code");
            File staged = ApkCode.snapshot(other.getPath());
            check(staged.isFile(), "The new copy was not published");
            check(!unleased.exists(), "An unused copy was not swept");
            check(leased.exists(), "A leased copy was swept");
            check(!stale.exists(), "A stale unfinished publication was kept");
            check(fresh.exists(), "A fresh unfinished publication was removed");
            check(!staleLock.exists(), "An old lock file without a copy was kept");
            check(freshLock.exists(), "A recent lock file was removed");
            check(new File(root, staged.getName() + ".lock").exists(), "The lock of a published copy was removed");
            check(first.exists(), "A copy of earlier content was swept while this process leases it");
        }
        lockIdentity(root);
        System.out.println("ApkCodeContractTest all passed: " + checks + " checks");
    }

    /**
     * A lease is kept only on the lock file its path still names: the open descriptor's
     * identity (fstat) is compared with the path's (lstat) after locking, so a lock file a
     * sweep removed, and that a later open created again, is not mistaken for the one held.
     */
    private static void lockIdentity(File root) throws Exception {
        File lock = new File(root, "5".repeat(64) + ".apk.lock");
        try (java.io.RandomAccessFile opened = new java.io.RandomAccessFile(lock, "rw")) {
            check(ApkCode.namesOpenedFile(opened.getFD(), lock.toPath()),
                    "The path of an open lock file does not name it");
            Files.delete(lock.toPath());
            check(!ApkCode.namesOpenedFile(opened.getFD(), lock.toPath()),
                    "A removed lock file was taken for the one its path no longer names");
            Files.write(lock.toPath(), new byte[0]);
            check(!ApkCode.namesOpenedFile(opened.getFD(), lock.toPath()),
                    "A lock file created again at the path was taken for the removed one held open");
        }
        try (java.io.RandomAccessFile recreated = new java.io.RandomAccessFile(lock, "rw")) {
            check(ApkCode.namesOpenedFile(recreated.getFD(), lock.toPath()),
                    "The recreated lock file is not named by its path");
        }
        Files.delete(lock.toPath());
        // The production lease accepts the lock file it created and holds (its path names it).
        // Its retry on a mismatch is not driven here: the race (a sweep removing the lock and
        // another open recreating it between lease()'s open and its lock) has no test hook;
        // the check lease() applies is the namesOpenedFile comparison exercised above.
        File source = apk(new File(root.getParentFile(), "sources"), "relocked.apk", "relocked launch code");
        File staged = ApkCode.snapshot(source.getPath());
        File stagedLock = new File(root, staged.getName() + ".lock");
        check(staged.isFile() && stagedLock.isFile(), "A lease over a fresh lock file was not taken");
    }
}
