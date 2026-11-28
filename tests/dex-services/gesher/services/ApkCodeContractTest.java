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

    public static void main(String[] args) throws Exception {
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
            check(first.exists(), "A copy of earlier content was swept while this process leases it");
        }
        System.out.println("ApkCodeContractTest all passed: " + checks + " checks");
    }
}
