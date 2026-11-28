/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Collections;
import java.util.Map;
import java.util.TreeMap;
import java.util.UUID;

/**
 * The user's choices about one installation of a package, made in the Control Center
 * ({@link SpecialAccess}), such as battery optimization ({@link PowerAllowlist}). Each row
 * names the installation's owner (ApkPackage.enabledStateOwner, PackageEnabledStore),
 * which an update keeps and an uninstall retires: a row whose owner is not the current
 * installation's decides nothing, so a reinstall starts without the old choices, as
 * Android drops them when a package is removed. Such rows are reclaimed by the next
 * commit (callers pass them as removals).
 *
 * <p>The system server is the single writer. A commit writes the whole snapshot to a new
 * file, syncs it and renames it over the old one before the new snapshot is published, so
 * a failed write changes neither the file nor memory. An unreadable or corrupt file
 * grants nothing: every choice reads as never made, which allows less than any choice the
 * user can make. Without a file (an app hosting its own services) the choices live in
 * memory and are never shared with the device. No framework dependency, so the file
 * behavior is host-testable.
 */
final class PackageChoiceStore {
    /** One installation's choice: {@code allowed} is the switch. */
    record Choice(String owner, boolean allowed) {
        Choice {
            if (owner == null || !UUID.fromString(owner).toString().equals(owner)) {
                throw new IllegalArgumentException("Invalid installation owner");
            }
        }
    }

    static final int MAX_PACKAGES = 20000;
    private static final long MAX_BYTES = 8L * 1024 * 1024;

    private final Path file;
    private final int magic;
    private volatile Map<String, Choice> choices;

    /** Durable choices in {@code file}; {@code magic} names what the file holds. */
    PackageChoiceStore(Path file, int magic) {
        this.file = file;
        this.magic = magic;
        choices = file == null ? Map.of() : read(file, magic);
    }

    /** Choices that live in memory only. */
    PackageChoiceStore() {
        this(null, 0);
    }

    static boolean validPackageName(String name) {
        return name != null && name.length() <= 255
                && name.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)*");
    }

    /** The package's row, whatever installation it names; null if none. */
    Choice get(String packageName) {
        return choices.get(packageName);
    }

    /** Every row, unmodifiable. */
    Map<String, Choice> snapshot() {
        return choices;
    }

    /**
     * Applies {@code changes} (a null value removes the package's row) and publishes them
     * once they are durable. Throws IllegalStateException with nothing changed when they
     * cannot be saved, IllegalArgumentException for an invalid package name.
     */
    synchronized void commit(Map<String, Choice> changes) {
        if (changes.isEmpty()) return;
        Map<String, Choice> next = new TreeMap<>(choices);
        for (var change : changes.entrySet()) {
            if (!validPackageName(change.getKey())) {
                throw new IllegalArgumentException("Invalid package name");
            }
            if (change.getValue() == null) next.remove(change.getKey());
            else next.put(change.getKey(), change.getValue());
        }
        if (next.size() > MAX_PACKAGES) throw new IllegalStateException("Too many package choices");
        if (file != null) persist(file, magic, next);
        choices = Collections.unmodifiableMap(next);
    }

    private static void persist(Path file, int magic, Map<String, Choice> snapshot) {
        Path temporary = null;
        try {
            Path parent = file.toAbsolutePath().getParent();
            Files.createDirectories(parent);
            temporary = Files.createTempFile(parent, "package-choices-", ".tmp");
            try (FileOutputStream bytes = new FileOutputStream(temporary.toFile());
                    DataOutputStream out = new DataOutputStream(new BufferedOutputStream(bytes))) {
                out.writeInt(magic);
                out.writeInt(snapshot.size());
                for (var item : snapshot.entrySet()) {
                    out.writeUTF(item.getKey());
                    out.writeUTF(item.getValue().owner());
                    out.writeBoolean(item.getValue().allowed());
                }
                out.flush();
                bytes.getFD().sync();
            }
            if (Files.size(temporary) > MAX_BYTES) throw new IOException("Package choices are too large");
            // Never delete-then-rename: without an atomic replacement the old file and
            // memory both stay as they were.
            Files.move(temporary, file, StandardCopyOption.ATOMIC_MOVE,
                    StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException | RuntimeException failure) {
            throw new IllegalStateException("Cannot save the package choices", failure);
        } finally {
            if (temporary != null) {
                try { Files.deleteIfExists(temporary); } catch (IOException ignored) { }
            }
        }
    }

    private static Map<String, Choice> read(Path file, int magic) {
        if (!Files.exists(file, LinkOption.NOFOLLOW_LINKS)) return Map.of();
        try {
            if (Files.isSymbolicLink(file) || !Files.isRegularFile(file, LinkOption.NOFOLLOW_LINKS)
                    || Files.size(file) > MAX_BYTES) {
                throw new IOException("Not a package choices file");
            }
            try (InputStream stream = Files.newInputStream(file);
                    DataInputStream in = new DataInputStream(new BufferedInputStream(stream))) {
                if (in.readInt() != magic) throw new IOException("Unknown package choices version");
                int count = in.readInt();
                if (count < 0 || count > MAX_PACKAGES) throw new IOException("Invalid package count");
                Map<String, Choice> result = new TreeMap<>();
                for (int i = 0; i < count; i++) {
                    String name = in.readUTF();
                    String owner = in.readUTF();
                    boolean allowed = in.readBoolean();
                    if (!validPackageName(name)) throw new IOException("Invalid package choice");
                    if (result.put(name, new Choice(owner, allowed)) != null) {
                        throw new IOException("Duplicate package");
                    }
                }
                if (in.read() != -1) throw new IOException("Trailing package choices data");
                return Collections.unmodifiableMap(result);
            }
        } catch (IOException | RuntimeException failure) {
            // Fail closed: a choice that cannot be read was never made.
            System.err.println("gesher: package choices " + file.getFileName()
                    + " unreadable, starting without them: " + failure);
            return Map.of();
        }
    }
}
