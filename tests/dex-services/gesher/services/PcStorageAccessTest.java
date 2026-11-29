/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.Manifest;
import android.app.AppOpsManager;
import android.os.Environment;
import android.os.IBinder;
import android.os.storage.StorageVolume;
import android.os.storage.VolumeInfo;

import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl;
import com.gesher.server.ApkPackage;
import com.gesher.server.Device;
import com.gesher.server.ExternalStorageAccess;
import com.gesher.server.PackageManagerService;
import com.gesher.server.PcStorageSettings;
import com.gesher.server.Services;
import com.gesher.server.SharedLibraryGraph;

import java.io.File;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.Collection;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.TimeUnit;

import sun.misc.Unsafe;

/**
 * Tests for {@link PcStorageSettings}, {@link Services.StorageService} PC volume
 * exposure, and {@link ExternalStorageAccess#canAccessPath} for PC storage.
 */
public final class PcStorageAccessTest {
    private static int checks;

    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
        checks++;
    }

    private static void writeSettings(File dataDir, String content) throws Exception {
        File systemDir = new File(dataDir, "system");
        Files.createDirectories(systemDir.toPath());
        Files.write(new File(systemDir, "pc-storage.properties").toPath(),
                content.getBytes(StandardCharsets.UTF_8));
    }

    private static void deleteTree(Path root) throws Exception {
        if (root == null || !Files.exists(root)) return;
        try (var stream = Files.walk(root)) {
            stream.sorted((a, b) -> b.compareTo(a)).forEach(p -> {
                try { Files.deleteIfExists(p); } catch (Exception ignored) { }
            });
        }
    }

    /**
     * A Windows drive that exists on this PC. Gesher's libcore is Linux's, so host
     * paths reach Java without a drive letter (the current drive) or as
     * {@code /mnt/<drive>}; the drive is found through those names, as the native
     * path layer maps them, starting with %SystemDrive%.
     */
    private static char existingDrive() {
        String systemDrive = System.getenv("SystemDrive");
        if (systemDrive != null && !systemDrive.isEmpty()) {
            char c = Character.toUpperCase(systemDrive.charAt(0));
            if (c >= 'A' && c <= 'Z'
                    && new File("/mnt/" + Character.toLowerCase(c)).isDirectory()) {
                return c;
            }
        }
        for (char c = 'C'; c <= 'Z'; c++) {
            if (new File("/mnt/" + Character.toLowerCase(c)).isDirectory()) return c;
        }
        throw new AssertionError("no Windows drive found under /mnt");
    }

    private static void testHostPathNames() {
        check(new File("/mnt/d").equals(PcStorageSettings.driveRoot('d')),
                "driveRoot('d') should be /mnt/d: " + PcStorageSettings.driveRoot('d'));
        check(new File("/mnt/z").equals(PcStorageSettings.driveRoot('Z')),
                "driveRoot('Z') should be /mnt/z: " + PcStorageSettings.driveRoot('Z'));
        String profile = System.getenv("USERPROFILE");
        File profileDir = PcStorageSettings.userProfileDir();
        if (profile != null && profile.length() >= 3 && profile.charAt(1) == ':') {
            String expected = "/mnt/" + Character.toLowerCase(profile.charAt(0))
                    + profile.substring(2).replace('\\', '/');
            check(profileDir != null && new File(expected).equals(profileDir),
                    "userProfileDir should be Gesher's name for USERPROFILE: " + profileDir);
            check(profileDir.isDirectory(), "userProfileDir should exist: " + profileDir);
        }
        char drive = existingDrive();
        check(PcStorageSettings.driveRoot(drive).isDirectory(),
                "driveRoot of an existing drive should be a directory: " + drive);
    }

    private static void testSettingsParsing() throws Exception {
        Path temp = Files.createTempDirectory("pc-storage-settings-");
        try {
            File dataDir = temp.toFile();
            PcStorageSettings missing = PcStorageSettings.load(dataDir);
            check(!missing.enabled(), "missing properties should default to disabled");
            check(missing.drives().isEmpty(), "missing properties should have no drives");

            writeSettings(dataDir, "pc_storage_enabled=false\npc_drives=D,E\n");
            PcStorageSettings disabled = PcStorageSettings.load(dataDir);
            check(!disabled.enabled(), "pc_storage_enabled=false should be disabled");
            check(disabled.drives().equals(List.of('D', 'E')), "drives should still parse");

            writeSettings(dataDir,
                    "pc_storage_enabled=true\npc_drives= d , E, d, 1, C:, f, 12, , Z \n");
            PcStorageSettings enabled = PcStorageSettings.load(dataDir);
            check(enabled.enabled(), "pc_storage_enabled=true should be enabled");
            check(enabled.drives().equals(List.of('D', 'E', 'C', 'F', 'Z')),
                    "drives should be uppercase, deduplicated, order-preserving: " + enabled.drives());
        } finally {
            deleteTree(temp);
        }
    }

    private static void testBlockedSystemPaths() {
        Path dataDir = Paths.get("D:\\gesher-data");
        String[] blocked = {
                "C:\\Windows",
                "c:\\windows\\system32\\cmd.exe",
                "C:\\Program Files\\App\\bin.exe",
                "C:\\Program Files (x86)\\App",
                "C:\\ProgramData\\Microsoft",
                "C:\\Recovery\\Logs",
                "C:\\$Recycle.Bin\\S-1-5-21",
                "C:\\System Volume Information\\tracking.log",
                "C:\\Boot\\BCD",
                "C:\\EFI\\Microsoft",
                "C:\\PerfLogs\\Admin",
                "C:\\MSOCache\\All Users",
                "C:\\pagefile.sys",
                "C:\\hiberfil.sys",
                "C:\\swapfile.sys",
                "C:\\bootmgr",
                "C:\\BOOTNXT",
                "C:\\bootmgr.efi",
                "C:\\Users\\alice\\AppData\\Local\\Temp",
                "C:\\Users\\alice\\.ssh\\id_rsa",
                "C:\\Users\\alice\\.gnupg\\secring.gpg",
                "C:\\Users\\alice\\.aws\\credentials",
                "C:\\Users\\alice\\.kube\\config",
                "C:\\Users\\alice\\.azure\\tokens.json",
                "C:\\Users\\alice\\NTUSER.DAT",
                "C:\\Users\\alice\\ntuser.dat.LOG1",
                "D:\\gesher-data",
                "D:\\gesher-data\\system\\packages.list",
                "d:/GESHER-DATA/system",
                "C:\\Users\\alice\\Documents\\..\\.ssh\\id_rsa",
                // Gesher's own names for the same host paths
                "/mnt/c/Windows/System32",
                "/mnt/e/Program Files/App",
                "/mnt/c/Users/alice/AppData/Roaming",
                "/mnt/d/gesher-data/system"
        };
        for (String p : blocked) {
            check(PcStorageSettings.isBlockedSystemPath(Paths.get(p), dataDir),
                    "expected blocked path: " + p);
        }

        String[] allowed = {
                "C:\\Users\\alice\\Documents\\report.pdf",
                "C:\\Users\\alice\\Documents\\AppData\\notes.txt",
                "C:\\Users\\alice\\Downloads\\photo.jpg",
                "D:\\",
                "D:\\Projects\\notes.txt",
                "D:\\gesher-data-other\\notes.txt",
                "/mnt/c/Users/alice/Documents/report.pdf",
                "/mnt/d/Projects/notes.txt"
        };
        for (String p : allowed) {
            check(!PcStorageSettings.isBlockedSystemPath(Paths.get(p), dataDir),
                    "expected allowed path: " + p);
        }

        Path customProfile = Paths.get("D:\\Profiles\\alice");
        String[] customBlocked = {
                "D:\\Profiles\\alice\\AppData\\Local\\Temp",
                "D:\\Profiles\\alice\\.ssh\\id_rsa",
                "D:\\Profiles\\alice\\.gnupg\\secring.gpg",
                "D:\\Profiles\\alice\\.aws\\credentials",
                "D:\\Profiles\\alice\\.kube\\config",
                "D:\\Profiles\\alice\\.azure\\tokens.json",
                "D:\\Profiles\\alice\\NTUSER.DAT",
                "D:\\Profiles\\alice\\ntuser.dat.LOG1"
        };
        for (String p : customBlocked) {
            check(PcStorageSettings.isBlockedSystemPath(Paths.get(p), dataDir, customProfile),
                    "expected custom profile blocked path: " + p);
        }
        String[] customAllowed = {
                "D:\\Profiles\\alice\\Documents\\report.pdf",
                "D:\\Profiles\\alice\\Documents\\AppData\\notes.txt"
        };
        for (String p : customAllowed) {
            check(!PcStorageSettings.isBlockedSystemPath(Paths.get(p), dataDir, customProfile),
                    "expected custom profile allowed path: " + p);
        }
    }

    private static void testStorageServiceVolumes() throws Exception {
        Path temp = Files.createTempDirectory("pc-storage-volumes-");
        try {
            File dataDir = new File(temp.toFile(), "data");
            Files.createDirectories(dataDir.toPath());
            Constructor<Services.StorageService> ctor =
                    Services.StorageService.class.getDeclaredConstructor(File.class);
            ctor.setAccessible(true);
            Services.StorageService service = ctor.newInstance(dataDir);

            // Disabled (default): exact 2 VolumeInfo / 1 StorageVolume behavior
            check(service.getVolumes(0).length == 2, "disabled getVolumes should return 2");
            check(service.getVolumeList(0, "gesher.services", 0).length == 1,
                    "disabled getVolumeList should return 1");

            // Enabled with a drive that exists on this PC
            char drive = existingDrive();
            writeSettings(dataDir, "pc_storage_enabled=true\npc_drives=" + drive + "\n");

            File userProfile = PcStorageSettings.userProfileDir();
            boolean hasUser = userProfile != null && userProfile.isDirectory();
            int expectedVolumes = 2 + (hasUser ? 1 : 0) + 1;
            int expectedStorageVolumes = 1 + (hasUser ? 1 : 0) + 1;

            VolumeInfo[] vols = service.getVolumes(0);
            check(vols.length == expectedVolumes,
                    "expected " + expectedVolumes + " VolumeInfo entries, got " + vols.length);

            VolumeInfo pcUserVol = null;
            VolumeInfo pcDriveVol = null;
            for (VolumeInfo v : vols) {
                if ("public:pc_user".equals(v.id)) pcUserVol = v;
                if (("public:pc_" + drive).equals(v.id)) pcDriveVol = v;
            }
            if (hasUser) {
                check(pcUserVol != null && pcUserVol.type == VolumeInfo.TYPE_PUBLIC
                                && "PC-USER".equals(pcUserVol.fsUuid)
                                && pcUserVol.mountUserId == 0
                                && "/storage/PC-USER".equals(pcUserVol.path)
                                && "/storage/PC-USER".equals(pcUserVol.internalPath)
                                && pcUserVol.isMountedWritable(),
                        "PC-USER VolumeInfo metadata mismatch");
            }
            check(pcDriveVol != null && pcDriveVol.type == VolumeInfo.TYPE_PUBLIC
                            && ("PC-" + drive).equals(pcDriveVol.fsUuid)
                            && pcDriveVol.mountUserId == 0
                            && ("/storage/PC-" + drive).equals(pcDriveVol.path)
                            && ("/storage/PC-" + drive).equals(pcDriveVol.internalPath)
                            && pcDriveVol.isMountedWritable(),
                    "PC-" + drive + " VolumeInfo metadata mismatch");

            StorageVolume[] svs = service.getVolumeList(0, "gesher.services", 0);
            check(svs.length == expectedStorageVolumes,
                    "expected " + expectedStorageVolumes + " StorageVolume entries, got " + svs.length);
            StorageVolume pcUserSv = null;
            StorageVolume pcDriveSv = null;
            for (StorageVolume sv : svs) {
                if ("PC-USER".equals(sv.getUuid())) pcUserSv = sv;
                if (("PC-" + drive).equals(sv.getUuid())) pcDriveSv = sv;
            }
            if (hasUser) {
                check(pcUserSv != null && svFlagsOk(pcUserSv)
                                && "PC User Files".equals(pcUserSv.getDescription(null))
                                && new File("/storage/PC-USER").equals(pcUserSv.getDirectory()),
                        "PC-USER StorageVolume mismatch");
            }
            check(pcDriveSv != null && svFlagsOk(pcDriveSv)
                            && ("PC Drive (" + drive + ":)").equals(pcDriveSv.getDescription(null))
                            && new File("/storage/PC-" + drive).equals(pcDriveSv.getDirectory()),
                    "PC-" + drive + " StorageVolume mismatch");
            check(service.getVolumeList(10, "gesher.services", 0).length == 0,
                    "non-zero user should receive no StorageVolumes");
        } finally {
            deleteTree(temp);
        }
    }

    private static boolean svFlagsOk(StorageVolume sv) {
        return sv.isRemovable() && !sv.isEmulated() && !sv.isPrimary()
                && Environment.MEDIA_MOUNTED.equals(sv.getState());
    }

    private static Unsafe unsafe() throws Exception {
        Field f = Unsafe.class.getDeclaredField("theUnsafe");
        f.setAccessible(true);
        return (Unsafe) f.get(null);
    }

    private static void set(Object obj, String fieldName, Object value) throws Exception {
        Field f = obj.getClass().getDeclaredField(fieldName);
        f.setAccessible(true);
        f.set(obj, value);
    }

    private static PackageManagerService createPm() throws Exception {
        Map<String, IBinder> created = Services.createInProcess(List.of());
        Services.installInProcess(created);
        Field sLast = Services.class.getDeclaredField("sLast");
        sLast.setAccessible(true);
        Object last = sLast.get(null);
        Field pmField = last.getClass().getDeclaredField("pm");
        pmField.setAccessible(true);
        return (PackageManagerService) pmField.get(last);
    }

    private static ApkPackage makePackage(Unsafe unsafe, String name, int uid, int targetSdk,
            boolean legacyFlag, String... permissions) throws Exception {
        PackageImpl parsed = (PackageImpl) PackageImpl.forTesting(name, "/data/app/" + name + "/base.apk");
        parsed.setTargetSdkVersion(targetSdk);
        parsed.setEnabled(true);
        parsed.setRequestLegacyExternalStorage(legacyFlag);
        for (String perm : permissions) {
            parsed.addUsesPermission(new ParsedUsesPermissionImpl(perm, 0, Set.of()));
        }
        ApkPackage pkg = (ApkPackage) unsafe.allocateInstance(ApkPackage.class);
        set(pkg, "packageName", name);
        set(pkg, "parsed", parsed);
        set(pkg, "apkPath", "/data/app/" + name + "/base.apk");
        set(pkg, "mUid", uid);
        set(pkg, "sharedLibraries", SharedLibraryGraph.EMPTY);
        pkg.setDataDir(new File(Device.dataDir(), "data/" + name).getPath());
        return pkg;
    }

    private static void admitPackages(PackageManagerService pm, Collection<ApkPackage> packages) throws Exception {
        Method allowlist = ApkPackage.class.getDeclaredMethod("setRestrictedPermissionAllowlist", Collection.class);
        Method admit = PackageManagerService.class.getDeclaredMethod("add", ApkPackage.class);
        allowlist.setAccessible(true);
        admit.setAccessible(true);
        for (ApkPackage pkg : packages) {
            allowlist.invoke(pkg, (Object) null);
            admit.invoke(pm, pkg);
        }
        Field events = PackageManagerService.class.getDeclaredField("mPackageEventExecutor");
        events.setAccessible(true);
        ((ExecutorService) events.get(pm)).submit(() -> { }).get(5, TimeUnit.SECONDS);
    }

    private static void testCanAccessPath() throws Exception {
        Unsafe u = unsafe();
        PackageManagerService pm = createPm();
        ApkPackage mgr = makePackage(u, "com.pc.mgr", 10300, 34, false,
                Manifest.permission.MANAGE_EXTERNAL_STORAGE);
        ApkPackage legacyRw = makePackage(u, "com.pc.legacyrw", 10301, 28, false,
                Manifest.permission.READ_EXTERNAL_STORAGE,
                Manifest.permission.WRITE_EXTERNAL_STORAGE);
        ApkPackage legacyRo = makePackage(u, "com.pc.legacyro", 10302, 29, true,
                Manifest.permission.READ_EXTERNAL_STORAGE);
        ApkPackage mediaRo = makePackage(u, "com.pc.mediaro", 10303, 33, false,
                Manifest.permission.READ_MEDIA_IMAGES);
        ApkPackage scoped = makePackage(u, "com.pc.scoped", 10304, 34, false);
        admitPackages(pm, List.of(mgr, legacyRw, legacyRo, mediaRo, scoped));
        pm.appOps().setUidMode(AppOpsManager.OP_MANAGE_EXTERNAL_STORAGE, mgr.uid(), AppOpsManager.MODE_ALLOWED);
        // Requested runtime permissions are not granted on admission: grant them as the
        // user would, so that each package has the storage access mode it stands for.
        pm.permissions().grantRuntimePermission(legacyRw.packageName,
                Manifest.permission.READ_EXTERNAL_STORAGE, "default:0", 0);
        pm.permissions().grantRuntimePermission(legacyRw.packageName,
                Manifest.permission.WRITE_EXTERNAL_STORAGE, "default:0", 0);
        pm.permissions().grantRuntimePermission(legacyRo.packageName,
                Manifest.permission.READ_EXTERNAL_STORAGE, "default:0", 0);
        pm.permissions().grantRuntimePermission(mediaRo.packageName,
                Manifest.permission.READ_MEDIA_IMAGES, "default:0", 0);
        check(ExternalStorageAccess.computePolicy(pm, mgr).mode() == ExternalStorageAccess.Mode.MANAGER,
                "com.pc.mgr should be MANAGER");
        check(ExternalStorageAccess.computePolicy(pm, legacyRw).mode() == ExternalStorageAccess.Mode.LEGACY_RW,
                "com.pc.legacyrw should be LEGACY_RW");
        check(ExternalStorageAccess.computePolicy(pm, legacyRo).mode() == ExternalStorageAccess.Mode.LEGACY_RO,
                "com.pc.legacyro should be LEGACY_RO");
        check(ExternalStorageAccess.computePolicy(pm, mediaRo).mode() == ExternalStorageAccess.Mode.MEDIA_RO,
                "com.pc.mediaro should be MEDIA_RO");
        check(ExternalStorageAccess.computePolicy(pm, scoped).mode() == ExternalStorageAccess.Mode.SCOPED,
                "com.pc.scoped should be SCOPED");

        File dataDir = new File(Device.dataDir());
        File propsFile = new File(dataDir, "system/pc-storage.properties");
        byte[] previous = Files.exists(propsFile.toPath()) ? Files.readAllBytes(propsFile.toPath()) : null;
        char drive = existingDrive();
        char unlistedDrive = drive == 'Z' ? 'Y' : 'Z';
        try {
            // Disabled: even MANAGER is denied
            writeSettings(dataDir, "pc_storage_enabled=false\npc_drives=" + drive + "\n");
            check(!ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName,
                            "/storage/PC-" + drive + "/Projects/file.txt", false),
                    "disabled PC storage must deny access");

            // Enabled
            writeSettings(dataDir, "pc_storage_enabled=true\npc_drives=" + drive + "\n");
            String okDrivePath = "/storage/PC-" + drive + "/GesherTestDocs/notes.txt";
            String okDriveImg = "/storage/PC-" + drive + "/GesherTestDocs/photo.jpg";
            String blockedDrivePath = "/storage/PC-" + drive + "/Windows/win.ini";
            String clampedBlocked = "/storage/PC-" + drive + "/../../Windows/win.ini";
            String clampedOk = "/storage/PC-" + drive + "/GesherTestDocs/../GesherTestDocs/notes.txt";

            check(ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName, okDrivePath, true),
                    "MANAGER should write non-blocked PC drive path");
            check(!ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName, blockedDrivePath, false),
                    "MANAGER must not read blocked Windows path");
            check(!ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName, clampedBlocked, false),
                    "clamped .. into Windows must be blocked");
            check(ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName, clampedOk, false),
                    "clamped .. to allowed path should succeed");
            check(!ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName,
                            "/storage/PC-" + unlistedDrive + "/notes.txt", false),
                    "unlisted drive must be denied");

            check(ExternalStorageAccess.canAccessPath(pm, legacyRw.uid(), legacyRw.packageName, okDrivePath, true),
                    "LEGACY_RW should write non-blocked PC drive path");
            check(ExternalStorageAccess.canAccessPath(pm, legacyRo.uid(), legacyRo.packageName, okDrivePath, false),
                    "LEGACY_RO should read non-blocked PC drive path");
            check(!ExternalStorageAccess.canAccessPath(pm, legacyRo.uid(), legacyRo.packageName, okDrivePath, true),
                    "LEGACY_RO must not write PC drive path");

            check(ExternalStorageAccess.canAccessPath(pm, mediaRo.uid(), mediaRo.packageName, okDriveImg, false),
                    "MEDIA_RO(IMAGES) should read image on PC drive");
            check(!ExternalStorageAccess.canAccessPath(pm, mediaRo.uid(), mediaRo.packageName, okDrivePath, false),
                    "MEDIA_RO(IMAGES) must not read .txt on PC drive");
            check(!ExternalStorageAccess.canAccessPath(pm, mediaRo.uid(), mediaRo.packageName, okDriveImg, true),
                    "MEDIA_RO must not write");

            check(!ExternalStorageAccess.canAccessPath(pm, scoped.uid(), scoped.packageName, okDrivePath, false),
                    "SCOPED must not read PC drive");
            check(!ExternalStorageAccess.canAccessPath(pm, scoped.uid(), scoped.packageName, okDrivePath, true),
                    "SCOPED must not write PC drive");

            File userProfile = PcStorageSettings.userProfileDir();
            if (userProfile != null && userProfile.isDirectory()) {
                check(ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName,
                                "/storage/PC-USER/Documents/report.pdf", false),
                        "MANAGER should read PC-USER Documents");
                check(!ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName,
                                "/storage/PC-USER/AppData/Local/Temp/x", false),
                        "MANAGER must not read PC-USER AppData");
                check(!ExternalStorageAccess.canAccessPath(pm, mgr.uid(), mgr.packageName,
                                "/storage/PC-USER/.ssh/id_rsa", false),
                        "MANAGER must not read PC-USER .ssh");
            }
        } finally {
            if (previous != null) {
                Files.write(propsFile.toPath(), previous);
            } else {
                Files.deleteIfExists(propsFile.toPath());
            }
        }
    }

    public static void main(String[] args) throws Exception {
        testHostPathNames();
        testSettingsParsing();
        testBlockedSystemPaths();
        testStorageServiceVolumes();
        testCanAccessPath();
        System.out.println("PcStorageAccessTest all passed: " + checks);
    }
}
