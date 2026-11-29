/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Properties;
import java.util.Set;

/**
 * Settings and system-path blocklist for exposing PC user files and pre-selected
 * drives as non-system Android public storage volumes.
 */
public final class PcStorageSettings {
    private static final String SETTINGS_RELATIVE_PATH = "system/pc-storage.properties";

    private static final Set<String> BLOCKED_ROOT_ENTRIES = Set.of(
            "windows",
            "program files",
            "program files (x86)",
            "programdata",
            "recovery",
            "$recycle.bin",
            "system volume information",
            "boot",
            "efi",
            "perflogs",
            "msocache",
            "pagefile.sys",
            "hiberfil.sys",
            "swapfile.sys",
            "bootmgr",
            "bootnxt",
            "bootmgr.efi");

    private static final Set<String> BLOCKED_USER_ENTRIES = Set.of(
            "appdata",
            ".ssh",
            ".gnupg",
            ".aws",
            ".kube",
            ".azure",
            ".android",
            ".docker",
            ".config",
            ".git-credentials",
            ".netrc",
            "_netrc");

    private final boolean mEnabled;
    private final List<Character> mDrives;

    private PcStorageSettings(boolean enabled, List<Character> drives) {
        mEnabled = enabled;
        mDrives = Collections.unmodifiableList(drives);
    }

    public static PcStorageSettings load() {
        return load(new File(Device.dataDir()));
    }

    public static PcStorageSettings load(File dataDir) {
        if (dataDir == null) {
            return new PcStorageSettings(false, List.of());
        }
        Properties props = Device.read(new File(dataDir, SETTINGS_RELATIVE_PATH));
        if (props == null) {
            return new PcStorageSettings(false, List.of());
        }
        boolean enabled = Boolean.parseBoolean(
                props.getProperty("pc_storage_enabled", "false").trim());
        List<Character> drives = parseDrives(props.getProperty("pc_drives", ""));
        return new PcStorageSettings(enabled, drives);
    }

    private static List<Character> parseDrives(String raw) {
        if (raw == null || raw.isEmpty()) {
            return List.of();
        }
        LinkedHashSet<Character> unique = new LinkedHashSet<>();
        for (String token : raw.split(",")) {
            String trimmed = token.trim().toUpperCase(Locale.ROOT);
            if (trimmed.length() == 1 || (trimmed.length() == 2 && trimmed.charAt(1) == ':')) {
                char c = trimmed.charAt(0);
                if (c >= 'A' && c <= 'Z') {
                    unique.add(c);
                }
            }
        }
        return new ArrayList<>(unique);
    }

    public boolean enabled() {
        return mEnabled;
    }

    public List<Character> drives() {
        return mDrives;
    }

    public static File userProfileDir() {
        String profile = System.getenv("USERPROFILE");
        if (profile == null || profile.isEmpty()) {
            return null;
        }
        return new File(profile);
    }

    public static File driveRoot(char drive) {
        char upper = Character.toUpperCase(drive);
        if (upper < 'A' || upper > 'Z') {
            throw new IllegalArgumentException("Invalid drive letter: " + drive);
        }
        return new File(upper + ":\\");
    }

    /**
     * Returns {@code true} if {@code canonPath} is a Windows system directory/file,
     * a sensitive user-profile entry, or inside {@code dataDir} ({@code $ANDROID_DATA}).
     */
    public static boolean isBlockedSystemPath(Path canonPath, Path dataDir) {
        File profile = userProfileDir();
        return isBlockedSystemPath(canonPath, dataDir, profile == null ? null : profile.toPath());
    }

    /**
     * Overload accepting an explicit {@code userProfile} directory for custom
     * {@code USERPROFILE} locations and testing.
     */
    public static boolean isBlockedSystemPath(Path canonPath, Path dataDir, Path userProfile) {
        if (canonPath == null) {
            return true;
        }
        Path normalized = canonPath.toAbsolutePath().normalize();
        if (dataDir != null) {
            Path normData = canonicalizeIfExists(dataDir);
            if (normalized.startsWith(normData)) {
                return true;
            }
        }
        int count = normalized.getNameCount();
        if (count >= 1) {
            String first = normalized.getName(0).toString().toLowerCase(Locale.ROOT);
            if (BLOCKED_ROOT_ENTRIES.contains(first)) {
                return true;
            }
            if (count >= 3 && "users".equals(first)
                    && isBlockedUserEntry(normalized.getName(2).toString())) {
                return true;
            }
        }
        if (userProfile != null) {
            Path normProfile = canonicalizeIfExists(userProfile);
            int profileCount = normProfile.getNameCount();
            if (normalized.startsWith(normProfile) && count > profileCount
                    && isBlockedUserEntry(normalized.getName(profileCount).toString())) {
                return true;
            }
        }
        return false;
    }

    private static boolean isBlockedUserEntry(String entry) {
        String lower = entry.toLowerCase(Locale.ROOT);
        return BLOCKED_USER_ENTRIES.contains(lower) || lower.startsWith("ntuser.dat");
    }

    private static Path canonicalizeIfExists(Path path) {
        Path normalized = path.toAbsolutePath().normalize();
        if (Files.exists(normalized)) {
            try {
                return normalized.toRealPath();
            } catch (IOException ignored) {
            }
        }
        return normalized;
    }
}
