/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.app.LoadedApk;
import android.content.ComponentName;
import android.content.pm.ApplicationInfo;
import android.content.pm.ComponentInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.PackageParser;
import android.content.pm.ProviderInfo;
import android.content.res.ApkAssets;
import android.content.res.AssetManager;
import android.content.res.CompatibilityInfo;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.os.Looper;
import android.util.DisplayMetrics;
import com.android.internal.os.ApplicationSharedMemory;
import com.gesher.server.ApkPackage;
import com.gesher.server.PackageManagerService;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Consumer;
import java.util.function.Supplier;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/** Real Installer publication, AOSP cluster parsing, split DEX loaders and resources. */
public final class SplitPackageContractTest {
    private static final String PACKAGE = "com.gesher.splitcontract";
    private static int checks;
    private static void require(boolean value, String reason) {
        if (!value) throw new AssertionError(reason);
        checks++;
    }
    private static Object construct(Class<?> type, Class<?>[] params, Object... args) throws Exception {
        Constructor<?> c = type.getDeclaredConstructor(params); c.setAccessible(true); return c.newInstance(args);
    }
    private static Method method(Class<?> type, String name, Class<?>... params) throws Exception {
        Method m = type.getDeclaredMethod(name, params); m.setAccessible(true); return m;
    }
    private static Field field(Class<?> type, String name) throws Exception {
        Field f = type.getDeclaredField(name); f.setAccessible(true); return f;
    }
    private static File cluster(File data, String name, Map<String, byte[]> files) throws IOException {
        return cluster(data, name, ".apks", files);
    }

    private static File cluster(File data, String name, String extension, Map<String, byte[]> files)
            throws IOException {
        File archive = new File(data, name + extension);
        try (ZipOutputStream out = new ZipOutputStream(new FileOutputStream(archive))) {
            for (Map.Entry<String, byte[]> entry : files.entrySet()) {
                out.putNextEntry(new ZipEntry(entry.getKey()));
                out.write(entry.getValue()); out.closeEntry();
            }
        }
        return archive;
    }
    private static void component(ComponentInfo component, String suffix, ApplicationInfo ai) {
        require((PACKAGE + "." + suffix).equals(component.name)
                && PACKAGE.equals(component.packageName)
                && "feature.entry".equals(component.splitName)
                && (PACKAGE + ":feature").equals(component.processName),
                "Feature component manifest identity/process was lost: " + suffix);
        require(component.applicationInfo.uid == ai.uid
                && ai.sourceDir.equals(component.applicationInfo.sourceDir)
                && component.applicationInfo.flags == ai.flags
                && component.applicationInfo.privateFlags == ai.privateFlags,
                "Feature component changed package ownership: " + suffix);
    }
    /** Shared with the host policy runner; the installed split fixture remains an ordinary APK. */
    public static void ordinaryApplicationPolicy(ApkPackage pkg, ApplicationInfo ai) {
        int publicFlags = ApplicationInfo.FLAG_DEBUGGABLE | ApplicationInfo.FLAG_LARGE_HEAP
                | ApplicationInfo.FLAG_USES_CLEARTEXT_TRAFFIC | ApplicationInfo.FLAG_HARDWARE_ACCELERATED
                | ApplicationInfo.FLAG_EXTRACT_NATIVE_LIBS | ApplicationInfo.FLAG_SUPPORTS_RTL
                | ApplicationInfo.FLAG_INSTALLED | ApplicationInfo.FLAG_HAS_CODE;
        int privateFlags = ApplicationInfo.PRIVATE_FLAG_DIRECT_BOOT_AWARE
                | ApplicationInfo.PRIVATE_FLAG_ISOLATED_SPLIT_LOADING
                | ApplicationInfo.PRIVATE_FLAG_ACTIVITIES_RESIZE_MODE_UNRESIZEABLE;
        require((ai.flags & publicFlags) == publicFlags
                && (ai.privateFlags & privateFlags) == privateFlags,
                "Parsed manifest policy flags were not published in ApplicationInfo");
        require((ai.flags & (ApplicationInfo.FLAG_ALLOW_BACKUP | ApplicationInfo.FLAG_SYSTEM)) == 0
                && (ai.privateFlags & ApplicationInfo.PRIVATE_FLAG_PRIVILEGED) == 0,
                "Absent or disabled manifest/install capabilities were invented");
        // AOSP ScanPackageUtils clears this request for ordinary packages. Keep
        // the request in the real APK so this is a negative policy assertion,
        // not a fixture which stops exercising the restricted manifest flag.
        require(pkg.parsed.isDefaultToDeviceProtectedStorage() && !pkg.isSystemAddon()
                && (ai.privateFlags & ApplicationInfo.PRIVATE_FLAG_DEFAULT_TO_DEVICE_PROTECTED_STORAGE) == 0,
                "Ordinary split APK acquired a system-only device-protected default");
        require(ai.credentialProtectedDataDir != null && ai.deviceProtectedDataDir != null
                && ai.credentialProtectedDataDir.equals(ai.dataDir)
                && !ai.credentialProtectedDataDir.equals(ai.deviceProtectedDataDir),
                "Ordinary split APK lost its CE default or separate explicit DE storage");
    }
    private static ApplicationInfo metadata(ApkPackage pkg) {
        PackageInfo info = pkg.packageInfo(ApkPackage.ALL);
        ApplicationInfo ai = info.applicationInfo;
        ordinaryApplicationPolicy(pkg, ai);
        require(Arrays.equals(ai.splitNames, new String[]{"feature.core", "feature.entry"})
                && Arrays.equals(info.splitNames, ai.splitNames),
                "Split names came from filenames or did not survive PackageInfo generation");
        require(ai.splitSourceDirs.length == 2
                && ai.splitSourceDirs[0].endsWith("/split_feature.core.apk")
                && ai.splitSourceDirs[1].endsWith("/split_feature.entry.apk")
                && Arrays.equals(ai.splitSourceDirs, ai.splitPublicSourceDirs),
                "Split paths were not the manifest-named files aligned with sorted split names");
        require(Arrays.equals(ai.splitClassLoaderNames, new String[]{"dalvik.system.PathClassLoader",
                "dalvik.system.DelegateLastClassLoader"}) && ai.requestsIsolatedSplitLoading(),
                "Isolated split class-loader policy was discarded");
        require(ai.splitDependencies != null && Arrays.equals(ai.splitDependencies.get(0), new int[]{-1})
                && Arrays.equals(ai.splitDependencies.get(1), new int[]{0})
                && Arrays.equals(ai.splitDependencies.get(2), new int[]{1}),
                "Feature-to-feature dependency graph is missing or incorrectly indexed");
        require(info.activities != null && info.activities.length == 1
                && info.services != null && info.services.length == 1
                && info.providers != null && info.providers.length == 1,
                "Feature activity/service/provider was not merged into the package");
        component(info.activities[0], "FeatureActivity", ai);
        component(info.services[0], "FeatureService", ai);
        component(info.providers[0], "FeatureProvider", ai);
        require(!info.services[0].exported && !info.providers[0].exported
                && (PACKAGE + ".READ").equals(info.providers[0].readPermission),
                "Feature privacy/permission declarations changed");
        require(info.permissions != null && info.permissions.length == 1
                && (PACKAGE + ".READ").equals(info.permissions[0].name)
                && PACKAGE.equals(info.permissions[0].packageName)
                && info.permissions[0].protectionLevel == android.content.pm.PermissionInfo.PROTECTION_SIGNATURE,
                "Split provider's signature permission lost its defining owner");
        require((PACKAGE + ".FeatureActivity").equals(pkg.launcherActivity(null).name),
                "Feature launcher activity was not discoverable");
        return ai;
    }
    private static void loadFeature(ApplicationInfo ai) throws Exception {
        // A null ActivityThread is AOSP's supported preloading path: exercise the real
        // LoadedApk loaders without registering this test process as the installed app.
        LoadedApk loaded = new LoadedApk(null, ai, CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO,
                null, false, true, false);
        Method splitLoader = method(LoadedApk.class, "getSplitClassLoader", String.class);
        ClassLoader core = (ClassLoader) splitLoader.invoke(loaded, "feature.core");
        ClassLoader entry = (ClassLoader) splitLoader.invoke(loaded, "feature.entry");
        require(entry.getParent() == core && core.getParent() == loaded.getClassLoader(),
                "Declared feature dependency did not select the parent class loader");
        require("dalvik.system.DelegateLastClassLoader".equals(entry.getClass().getName()),
                "Feature's manifest-selected loader implementation was ignored");
        require("base:core:entry".equals(entry.loadClass(PACKAGE + ".EntryMarker")
                .getMethod("value").invoke(null)), "Split DEX could not call its base/feature dependency");
        require(entry.loadClass(PACKAGE + ".FeatureActivity").getClassLoader() == entry
                && entry.loadClass(PACKAGE + ".FeatureProvider").getClassLoader() == entry,
                "Feature components were defined by the wrong loader");
        try {
            loaded.getClassLoader().loadClass(PACKAGE + ".EntryMarker");
            throw new AssertionError("Base loader gained an isolated feature's classes");
        } catch (ClassNotFoundException expected) { checks++; }
        try {
            splitLoader.invoke(loaded, "feature.absent");
            throw new AssertionError("Unknown split loaded");
        } catch (InvocationTargetException expected) {
            require(expected.getCause() instanceof PackageManager.NameNotFoundException,
                    "Unknown split did not preserve NameNotFoundException");
        }
        String[] paths = (String[]) method(LoadedApk.class, "getSplitPaths", String.class)
                .invoke(loaded, "feature.entry");
        require(Arrays.equals(paths, ai.splitSourceDirs), "Feature resources omitted a dependency");
        AssetManager.Builder builder = new AssetManager.Builder().addApkAssets(ApkAssets.loadFromPath(ai.sourceDir));
        for (String path : paths) builder.addApkAssets(ApkAssets.loadFromPath(path));
        try (AssetManager assets = builder.build()) {
            DisplayMetrics metrics = new DisplayMetrics(); metrics.setToDefaults();
            Configuration config = new Configuration(); config.setToDefaults();
            Resources resources = new Resources(assets, metrics, config);
            for (String part : new String[]{"base", "core", "entry"}) {
                int id = resources.getIdentifier(part + "_value", "string", PACKAGE);
                require(id != 0 && (part + "-resource").equals(resources.getString(id)),
                        "Missing real compiled " + part + " resource");
            }
        }
    }
    @SuppressWarnings("unchecked")
    public static void main(String[] args) throws Exception {
        require(args.length == 1, "Pass split-package-fixtures.zip");
        System.loadLibrary("android_runtime");
        // Installer publishes PackageManager cache nonces on every actual update.
        // This isolated server VM needs the same writable native region that
        // SystemServer establishes before it accepts the first installation.
        ApplicationSharedMemory.setInstance(ApplicationSharedMemory.create());
        require(ApplicationSharedMemory.getInstance().isMutable(),
                "Split installer fixture did not acquire writable native cache memory");
        AssetManager.createSystemAssetsInZygoteLocked(false,
                System.getenv("ANDROID_ROOT") + "/framework/framework-res.apk");
        if (Looper.myLooper() == null) Looper.prepareMainLooper();
        File data = Files.createTempDirectory("gesher-split-package-").toFile();
        android.system.Os.setenv("ANDROID_DATA", data.getPath(), true);
        android.system.Os.setenv("GESHER_MICROG_SPOOF", "0", true);
        Map<String, byte[]> inputs = new LinkedHashMap<>();
        try (ZipFile zip = new ZipFile(args[0])) {
            for (String name : new String[]{"base", "core", "entry", "entry-revised", "core-major", "foreign",
                    "base-required", "core-typed", "base-required-signed", "base-signed", "core-signed",
                    "entry-signed", "entry-revised-signed", "core-typed-signed", "core-major-signed",
                    "foreign-signed", "core-foreign-signer-signed", "core-foreign-abi-signed",
                    "foreign-incompatible-signed"}) {
                try (java.io.InputStream in = zip.getInputStream(zip.getEntry(name + ".apk"))) {
                    inputs.put(name, in.readAllBytes());
                }
            }
        }
        Map<String, byte[]> good = new LinkedHashMap<>();
        good.put("base.apk", inputs.get("base"));
        // Physical order intentionally contradicts manifest name/dependency order.
        good.put("split_a_entry.apk", inputs.get("entry"));
        good.put("split_z_core.apk", inputs.get("core"));
        File archive = cluster(data, "valid", good);
        PackageManagerService pm = new PackageManagerService(Collections.emptyList());
        field(PackageManagerService.class, "mPackageEventSender").set(pm, (Consumer<android.content.Intent>) event -> {});
        Class<?> atmType = Class.forName("com.gesher.server.ActivityTaskManagerService");
        Object atm = construct(atmType, new Class<?>[]{PackageManagerService.class}, pm);
        Class<?> installerType = Class.forName("com.gesher.server.Installer");
        Object installer = construct(installerType, new Class<?>[]{PackageManagerService.class, atmType, Map.class},
                pm, atm, new LinkedHashMap<>());
        Method install = method(installerType, "install", String.class);
        String[] result = (String[]) install.invoke(installer, archive.getPath());
        require("installed".equals(result[1]), "Valid cluster was not installed");
        File installedCode = new File(result[2]);
        require(installedCode.equals(installedCode.getCanonicalFile())
                && new File(data.getCanonicalFile(), "app").equals(installedCode.getParentFile()),
                "Installer retained a host path alias instead of canonical installed code: " + installedCode);
        require(Files.readAllLines(new File(data, "system/packages.list").toPath()).stream()
                .anyMatch(line -> line.startsWith(PACKAGE + "\t" + installedCode.getPath() + "\t")),
                "Registry lost the canonical installed generation");
        ApplicationInfo ai = metadata(pm.get(PACKAGE));
        require(archive.canWrite(), "Installing APKs modified the input archive permissions");
        requireReadOnlyCode(ai);
        loadFeature(ai);
        Class<?> notifications = Class.forName("com.gesher.server.NotificationManagerService");
        Class<?> amType = Class.forName("com.gesher.server.ActivityManagerService");
        Object am = construct(amType, new Class<?>[]{atmType, PackageManagerService.class, notifications},
                atm, pm, construct(notifications, new Class<?>[0]));
        Object providers = field(amType, "mProviders").get(am);
        Method providersFor = method(providers.getClass(), "providersFor", ApplicationInfo.class);
        ApplicationInfo secondary = new ApplicationInfo(ai); secondary.processName = PACKAGE + ":feature";
        require(((List<ProviderInfo>) providersFor.invoke(providers, ai)).isEmpty()
                && ((List<ProviderInfo>) providersFor.invoke(providers, secondary)).size() == 1,
                "Feature provider was assigned to the wrong app process");
        require(pm.getProviderInfo(new ComponentName("fixture.not.installed",
                PACKAGE + ".FeatureProvider"), 0, 0) == null,
                "Feature provider became owned by an unrelated package");
        ApkPackage beforeRecompile = pm.get(PACKAGE);
        File oatDirectory = (File) method(Class.forName("com.gesher.server.Dexopt"),
                "oatDir", String.class).invoke(null, installedCode.getPath());
        Files.deleteIfExists(new File(oatDirectory, "base.odex").toPath());
        result = (String[]) install.invoke(installer, archive.getPath());
        require("unchanged".equals(result[1]), "Same archive did not use unchanged path");
        require(pm.get(PACKAGE) == beforeRecompile,
                "Rebuilding unchanged compiled code retired the running package identity");
        metadata(pm.get(PACKAGE));
        // A lone unchanged base keeps its installed splits, including their graph.
        File baseOnly = new File(data, "base-only.apk"); Files.write(baseOnly.toPath(), inputs.get("base"));
        result = (String[]) install.invoke(installer, baseOnly.getPath());
        require("unchanged".equals(result[1]), "Unchanged lone base discarded installed splits");
        metadata(pm.get(PACKAGE));
        // An unchanged reinstall restores a read-only attribute that was lost since install.
        require(new File(ai.sourceDir).setWritable(true), "Could not make the installed base writable");
        result = (String[]) install.invoke(installer, archive.getPath());
        require("unchanged".equals(result[1]), "Same archive did not use the unchanged path after the attribute was lost");
        requireReadOnlyCode(metadata(pm.get(PACKAGE)));
        // Reproduce an older installation without replacing the installed bytes.
        require(new File(ai.sourceDir).setWritable(true), "Could not prepare a writable installed base");
        for (String split : ai.splitSourceDirs) {
            require(new File(split).setWritable(true), "Could not prepare a writable installed split: " + split);
        }
        List<ApkPackage> reloaded = (List<ApkPackage>) method(installerType, "loadInstalled").invoke(null);
        require(reloaded.size() == 1, "Cluster vanished on registry reload");
        require(new File(reloaded.get(0).apkPath).getParentFile().equals(installedCode),
                "Registry reload changed the canonical installed generation");
        ApplicationInfo reloadedInfo = metadata(reloaded.get(0));
        requireReadOnlyCode(reloadedInfo);
        loadFeature(reloadedInfo);
        installedCodeRepair(data, installerType, installedCode, ai, installer, install, archive);
        File external = new File(data, "external"); external.mkdirs();
        File externalBase = new File(external, "base.apk"); Files.write(externalBase.toPath(), inputs.get("base"));
        Files.write(new File(external, "split_unrelated.apk").toPath(), inputs.get("foreign"));
        require(ApkPackage.parse(externalBase.getPath()).applicationInfo(0).splitNames == null,
                "Single-APK parse absorbed an unrelated sibling APK");
        try {
            method(ApkPackage.class, "parseCodeDirectory", String.class).invoke(null, external.getPath());
            throw new AssertionError("External directory accepted as installed package code");
        } catch (InvocationTargetException expected) {
            require(expected.getCause() instanceof SecurityException, "External cluster failed for the wrong reason");
        }
        invalidUpdates(data, inputs, good, pm, installer, install);
        for (String extension : new String[]{".xapk", ".apkm", ".APK+"}) {
            File equivalent = cluster(data, "equivalent", extension, good);
            result = (String[]) install.invoke(installer, equivalent.getPath());
            require("unchanged".equals(result[1]), extension + " changed identical installed APKs");
        }
        // The content, not the suffix, decides: a lone base APK saved as .xapk is that APK.
        File plainNamedBundle = new File(data, "base-only.xapk");
        Files.write(plainNamedBundle.toPath(), inputs.get("base"));
        result = (String[]) install.invoke(installer, plainNamedBundle.getPath());
        require("unchanged".equals(result[1]), "A base APK saved as .xapk was not installed as that APK");
        metadata(pm.get(PACKAGE));
        Map<String, byte[]> arbitraryNames = new LinkedHashMap<>();
        arbitraryNames.put("apks/display.apk", inputs.get("entry"));
        arbitraryNames.put("apks/assets.apk", inputs.get("core"));
        arbitraryNames.put("apks/application.apk", inputs.get("base"));
        File renamed = cluster(data, "renamed", ".apk+", arbitraryNames);
        result = (String[]) install.invoke(installer, renamed.getPath());
        // Files are named by their manifests, so other archive names are the same install.
        require("unchanged".equals(result[1]), "APK+ entry names changed the manifest-identified cluster");
        ApplicationInfo renamedInfo = pm.get(PACKAGE).applicationInfo(0);
        require(Arrays.equals(renamedInfo.splitNames, new String[]{"feature.core", "feature.entry"}),
                "Arbitrary archive names dropped required feature splits");
        loadFeature(renamedInfo);
        bundletoolApkSet(data, inputs, pm, installer, install);
        cachedSourceUpdates(data, inputs);
        looseCompanionFiltering(data, inputs);
        codeRootBoundary(data, installerType);
        inheritedSplitSessions(data, inputs);
        standaloneRelaunch(data, inputs);
        System.out.println("SplitPackageContractTest all passed: " + checks + " checks");
    }

    /**
     * A split-less standalone APK launched twice through install(path). The second launch
     * finds its recorded source (same path, size and time), so the APK's bytes are not
     * compared, but the installed code is checked against its recorded digest first: intact
     * code is launched (its read-only attribute restored), code that cannot be read now is
     * launched unverified and left as it is, and code that differs from its digest falls
     * through to the full byte comparison, which installs it again from what it compares.
     */
    @SuppressWarnings("unchecked")
    private static void standaloneRelaunch(File parent, Map<String, byte[]> inputs) throws Exception {
        File data = new File(parent, "standalone-device");
        File sources = new File(data, "source");
        require(sources.mkdirs(), "Could not create the standalone fixture");
        android.system.Os.setenv("ANDROID_DATA", data.getPath(), true);
        File apk = new File(sources, "standalone.apk");
        Files.write(apk.toPath(), inputs.get("base"));
        PackageManagerService pm = new PackageManagerService(Collections.emptyList());
        field(PackageManagerService.class, "mPackageEventSender").set(pm,
                (Consumer<android.content.Intent>) event -> {});
        Class<?> atmType = Class.forName("com.gesher.server.ActivityTaskManagerService");
        Object atm = construct(atmType, new Class<?>[]{PackageManagerService.class}, pm);
        Class<?> installerType = Class.forName("com.gesher.server.Installer");
        Object installer = construct(installerType, new Class<?>[]{PackageManagerService.class, atmType, Map.class},
                pm, atm, new LinkedHashMap<>());
        Method install = method(installerType, "install", String.class);
        String[] result = (String[]) install.invoke(installer, apk.getPath());
        require("installed".equals(result[1]) && pm.get(PACKAGE).applicationInfo(0).splitNames == null,
                "The split-less APK was not installed on its own");
        File code = new File(result[2]);
        File base = new File(code, "base.apk");
        require(base.isFile() && !base.canWrite(), "The installed standalone base is writable");
        Map<String, String[]> digests = (Map<String, String[]>) field(installerType, "mCodeDigests").get(installer);
        String[] recorded = digests.get(PACKAGE);
        require(recorded != null && recorded[0].equals(code.getName()) && recorded[1].matches("base\\.apk=[0-9a-f]{64}"),
                "The standalone install recorded no code digest");
        Field failure = field(installerType, "sTestCodeManifestFailure");

        // The APK's bytes change but keep their size and time: only the recorded source can
        // answer the second launch, and it reads nothing but the installed code.
        long length = apk.length();
        long time = apk.lastModified();
        byte[] unparsable = new byte[(int) length];
        Arrays.fill(unparsable, (byte) 0x5a);
        Files.write(apk.toPath(), unparsable);
        require(apk.setLastModified(time) && apk.length() == length && apk.lastModified() == time,
                "Could not keep the source's size and time");

        // Intact code that lost its read-only attribute: verified against its digest, launched,
        // made read-only again; the recorded digest stays.
        require(base.setWritable(true), "Could not make the installed base writable");
        result = (String[]) install.invoke(installer, apk.getPath());
        require("unchanged".equals(result[1]) && code.getPath().equals(result[2]),
                "The second launch did not use the recorded source");
        require(!base.canWrite(), "Verified standalone code was not made read-only again");
        require(digests.get(PACKAGE) == recorded, "A verified launch replaced the recorded digest");

        // Code that cannot be read now (IOException): logged, launched unverified, not marked.
        require(base.setWritable(true), "Could not make the installed base writable");
        failure.set(null, new IOException("sharing violation"));
        try {
            result = (String[]) install.invoke(installer, apk.getPath());
        } finally {
            failure.set(null, null);
        }
        require("unchanged".equals(result[1]) && code.getPath().equals(result[2]),
                "A launch over unreadable standalone code did not continue");
        require(base.canWrite(), "Unverified standalone code was marked read-only");
        require(digests.get(PACKAGE) == recorded, "An unverified launch changed the recorded digest");

        // Code that differs from its digest (SecurityException): the launch falls through to
        // the full comparison, which reads the APK itself; the unparsable bytes fail it.
        String[] corrupt = {code.getName(), "base.apk=" + "0".repeat(64)};
        digests.put(PACKAGE, corrupt);
        try {
            install.invoke(installer, apk.getPath());
            throw new AssertionError("Corrupted standalone code was launched without the byte comparison");
        } catch (InvocationTargetException compared) {
            require(!(compared.getCause() instanceof SecurityException
                    && String.valueOf(compared.getCause().getMessage()).contains("INSTALLED_CODE_CORRUPT")),
                    "The digest mismatch did not fall through to the byte comparison: " + compared.getCause());
        }
        require(base.canWrite() && digests.get(PACKAGE) == corrupt,
                "A failed comparison marked or re-baselined the corrupted code");

        // With the real APK (same size and time) the full comparison finds the same package
        // and makes the installed code the new baseline.
        Files.write(apk.toPath(), inputs.get("base"));
        require(apk.setLastModified(time), "Could not restore the source's time");
        result = (String[]) install.invoke(installer, apk.getPath());
        require("unchanged".equals(result[1]), "The byte comparison did not accept the same APK");
        String[] rebaselined = digests.get(PACKAGE);
        require(rebaselined != corrupt && rebaselined[1].equals(recorded[1])
                && rebaselined[0].equals(new File(result[2]).getName()),
                "The byte comparison did not record the installed code's digest");
        require(!new File(result[2], "base.apk").canWrite(), "Byte-compared standalone code is writable");
    }

    /**
     * Installed code is repaired at every load, not once: a lost read-only attribute is
     * restored, code with no recorded digest gets a baseline, and code whose recorded
     * digest differs is reported corrupted and is neither loaded nor marked read-only.
     */
    @SuppressWarnings("unchecked")
    private static void installedCodeRepair(File data, Class<?> installerType, File installedCode,
            ApplicationInfo info, Object installer, Method install, File archive) throws Exception {
        File registry = new File(data, "system/packages.list");
        String good = Files.readString(registry.toPath());
        String digestRow = "# code-digest\t" + PACKAGE + "\t" + installedCode.getName() + "\t";
        require(good.contains(digestRow), "Install did not record a code digest");
        require(!good.contains("# code-readonly"), "A one-time migration marker is still written");
        Method load = method(installerType, "loadInstalled");

        // The attribute is lost after the first load: the next load restores it.
        require(new File(info.sourceDir).setWritable(true), "Could not make the base writable again");
        List<ApkPackage> reloaded = (List<ApkPackage>) load.invoke(null);
        require(reloaded.size() == 1, "Package vanished while repairing read-only code");
        requireReadOnlyCode(metadata(reloaded.get(0)));

        // Trust on first use: no recorded digest, so the current bytes become the baseline.
        StringBuilder withoutDigests = new StringBuilder();
        for (String line : good.split("\n", -1)) {
            if (!line.startsWith("# code-digest\t")) withoutDigests.append(line).append('\n');
        }
        Files.writeString(registry.toPath(), withoutDigests.toString().replaceAll("\n+$", "\n"));
        require(new File(info.sourceDir).setWritable(true), "Could not make the base writable");
        reloaded = (List<ApkPackage>) load.invoke(null);
        require(reloaded.size() == 1, "Code without a digest was not adopted");
        requireReadOnlyCode(metadata(reloaded.get(0)));
        require(Files.readString(registry.toPath()).contains(digestRow),
                "The baseline digest of adopted code was not recorded");

        // A recorded digest that does not match is corrupted code: not loaded, not blessed.
        String tampered = Files.readString(registry.toPath()).replaceAll(
                "(?m)^(" + java.util.regex.Pattern.quote(digestRow) + ")base\\.apk=[0-9a-f]{64}",
                "$1base.apk=" + "0".repeat(64));
        require(!tampered.equals(Files.readString(registry.toPath())), "Could not tamper with the digest");
        Files.writeString(registry.toPath(), tampered);
        require(new File(info.sourceDir).setWritable(true), "Could not make the base writable");
        reloaded = (List<ApkPackage>) load.invoke(null);
        require(reloaded.isEmpty(), "Code that differs from its recorded digest was loaded");
        require(new File(info.sourceDir).canWrite(), "Corrupted code was marked read-only");
        require(Files.readString(registry.toPath()).contains("base.apk=" + "0".repeat(64)),
                "A mismatching digest was silently replaced");

        // Back to the real digest: the package loads again and is read-only.
        Files.writeString(registry.toPath(), good);
        reloaded = (List<ApkPackage>) load.invoke(null);
        require(reloaded.size() == 1, "Package did not recover once its digest matched");
        requireReadOnlyCode(metadata(reloaded.get(0)));

        // An APK added to, or missing from, the recorded set is corrupted code as well.
        String[] changes = {
                // recorded set lacks one APK: the directory has an extra one
                "(?m)^(" + java.util.regex.Pattern.quote(digestRow) + "[^\n]*);[^;\n]+$",
                // recorded set names an APK the directory does not have
                "(?m)^(" + java.util.regex.Pattern.quote(digestRow) + "[^\n]*)$"};
        String[] replacements = {"$1", "$1;split_ghost.apk=" + "0".repeat(64)};
        for (int i = 0; i < changes.length; i++) {
            String changed = good.replaceAll(changes[i], replacements[i]);
            require(!changed.equals(good), "Could not change the recorded APK set (case " + i + ")");
            Files.writeString(registry.toPath(), changed);
            require(new File(info.sourceDir).setWritable(true), "Could not make the base writable");
            reloaded = (List<ApkPackage>) load.invoke(null);
            require(reloaded.isEmpty(), "An APK set that differs from the recorded one was loaded (case " + i + ")");
            require(new File(info.sourceDir).canWrite(), "Corrupted APK set was marked read-only (case " + i + ")");
        }
        Files.writeString(registry.toPath(), good);
        reloaded = (List<ApkPackage>) load.invoke(null);
        require(reloaded.size() == 1, "Package did not recover after the APK set matched");
        requireReadOnlyCode(metadata(reloaded.get(0)));

        // Code that cannot be read right now is kept and repaired at the next boot.
        java.lang.reflect.Field failure = installerType.getDeclaredField("sTestCodeManifestFailure");
        failure.setAccessible(true);
        require(new File(info.sourceDir).setWritable(true), "Could not make the base writable");
        failure.set(null, new java.io.IOException("sharing violation"));
        try {
            reloaded = (List<ApkPackage>) load.invoke(null);
        } finally {
            failure.set(null, null);
        }
        require(reloaded.size() == 1, "A package whose code could not be read was dropped");
        require(new File(info.sourceDir).canWrite(), "Unverified code was marked read-only");
        reloaded = (List<ApkPackage>) load.invoke(null);
        require(reloaded.size() == 1, "The package was not kept at the next boot");
        requireReadOnlyCode(metadata(reloaded.get(0)));

        java.lang.reflect.Field digestsField = installer.getClass().getDeclaredField("mCodeDigests");
        digestsField.setAccessible(true);
        Map<String, String[]> digests = (Map<String, String[]>) digestsField.get(installer);
        String zeros = "base.apk=" + "0".repeat(64);
        Method explicitInstall = installerType.getDeclaredMethod("install", String.class, boolean.class);
        explicitInstall.setAccessible(true);

        // The same archive again over code that cannot be read now. This archive has splits,
        // so recordedSource() does not apply and the bytes are compared in full; the code is
        // unverified, so the existing digest stays and nothing is marked read-only.
        String[] stale = {installedCode.getName(), zeros};
        digests.put(PACKAGE, stale);
        require(new File(info.sourceDir).setWritable(true), "Could not make the base writable");
        failure.set(null, new java.io.IOException("sharing violation"));
        String[] launched;
        try {
            launched = (String[]) install.invoke(installer, archive.getPath());
        } finally {
            failure.set(null, null);
        }
        require("unchanged".equals(launched[1]), "A launch with unreadable code did not continue");
        require(digests.get(PACKAGE) == stale, "An unreadable launch replaced or dropped the recorded digest");
        require(new File(info.sourceDir).canWrite(), "An unverified launch marked the code read-only");

        // With readable code that no longer matches, the full byte comparison of the archive
        // (splits included) makes the installed code the baseline again.
        launched = (String[]) install.invoke(installer, archive.getPath());
        require("unchanged".equals(launched[1]), "A launch over corrupted code did not fall through to the byte comparison");
        require(digests.get(PACKAGE) != stale && !digests.get(PACKAGE)[1].equals(zeros),
                "The stale digest survived a byte-compared launch");
        requireReadOnlyCode(metadata(reloaded.get(0)));

        // Recovery by an explicit reinstall (bytes always compared) records a fresh digest.
        digests.put(PACKAGE, new String[] {installedCode.getName(), zeros});
        Files.writeString(registry.toPath(), Files.readString(registry.toPath()).replaceAll(
                "(?m)^(" + java.util.regex.Pattern.quote(digestRow) + ")base\\.apk=[0-9a-f]{64}", "$1" + zeros));
        require(new File(info.sourceDir).setWritable(true), "Could not make the base writable");
        String[] result = (String[]) explicitInstall.invoke(installer, archive.getPath(), true);
        require("unchanged".equals(result[1]), "Reinstall of the same archive was not unchanged");
        requireReadOnlyCode(metadata(reloaded.get(0)));
        require(!digests.get(PACKAGE)[1].equals(zeros), "The reinstall kept the stale digest in memory");
        String afterReinstall = Files.readString(registry.toPath());
        require(afterReinstall.contains(digestRow) && !afterReinstall.contains(zeros),
                "An unchanged reinstall did not record a fresh digest");
        reloaded = (List<ApkPackage>) load.invoke(null);
        require(reloaded.size() == 1, "Package did not load after the reinstall");

        // A lone base over a package with splits does not compare the splits, so it must not
        // re-baseline them: with a stale digest and a writable split it is refused.
        File lone = new File(data, "lone-base-repair.apk");
        Files.copy(new File(info.sourceDir).toPath(), lone.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        String[] loneStale = {installedCode.getName(), zeros};
        digests.put(PACKAGE, loneStale);
        String splitPath = info.splitSourceDirs[0];
        require(new File(splitPath).setWritable(true), "Could not make a split writable");
        try {
            explicitInstall.invoke(installer, lone.getPath(), true);
            throw new AssertionError("A lone base installed over unverified splits");
        } catch (InvocationTargetException refused) {
            require(refused.getCause() instanceof SecurityException
                    && String.valueOf(refused.getCause().getMessage()).contains("INSTALLED_CODE_CORRUPT"),
                    "The lone base failed for the wrong reason: " + refused.getCause());
        }
        require(digests.get(PACKAGE) == loneStale, "A lone base re-baselined splits it did not compare");
        require(new File(splitPath).canWrite(), "A lone base marked unverified splits read-only");
        // The full archive compares everything and recovers.
        result = (String[]) explicitInstall.invoke(installer, archive.getPath(), true);
        require("unchanged".equals(result[1]), "The full archive did not recover the package");
        require(!digests.get(PACKAGE)[1].equals(zeros), "Recovery kept the stale digest");
        requireReadOnlyCode(metadata(reloaded.get(0)));

        // The recorded-source launch (only path, size and time matched) goes through the
        // seven-argument unchanged() with bytesCompared=false: it keeps and verifies the
        // existing digest instead of re-baselining. recordedSource() itself applies only to a
        // package installed without splits, which this fixture is not, so unchanged() is
        // called directly, as install() does for that launch.
        Class<?> sourceType = Class.forName("com.gesher.server.PackageInstallSource");
        Object entry = ((Map<?, ?>) field(installerType, "mEntries").get(installer)).get(PACKAGE);
        Method launch = installerType.getDeclaredMethod("unchanged", String.class, String.class,
                ApkPackage.class, entry.getClass(), sourceType, java.util.Collection.class, Runnable.class);
        launch.setAccessible(true);
        ApkPackage parsed = (ApkPackage) method(ApkPackage.class, "parseCodeDirectory", String.class)
                .invoke(null, installedCode.getPath());
        String[] pinned = {installedCode.getName(), zeros};
        digests.put(PACKAGE, pinned);
        require(new File(info.sourceDir).setWritable(true), "Could not make the base writable");
        failure.set(null, new java.io.IOException("sharing violation"));
        try {
            String[] answer = (String[]) launch.invoke(installer, archive.getPath(), PACKAGE, parsed, entry, null, null, null);
            require("unchanged".equals(answer[1]), "A recorded-source launch over unreadable code did not continue");
        } finally {
            failure.set(null, null);
        }
        require(digests.get(PACKAGE) == pinned, "An unreadable recorded-source launch changed the digest");
        require(new File(info.sourceDir).canWrite(), "An unverified recorded-source launch marked the code read-only");
        try {
            launch.invoke(installer, archive.getPath(), PACKAGE, parsed, entry, null, null, null);
            throw new AssertionError("A recorded-source launch accepted code that differs from its digest");
        } catch (InvocationTargetException corrupted) {
            require(corrupted.getCause() instanceof SecurityException
                    && String.valueOf(corrupted.getCause().getMessage()).contains("INSTALLED_CODE_CORRUPT"),
                    "The recorded-source launch failed for the wrong reason: " + corrupted.getCause());
        }
        require(digests.get(PACKAGE) == pinned, "A recorded-source launch re-baselined without comparing bytes");
        require(new File(info.sourceDir).canWrite(), "Corrupted code was marked read-only by a launch");
        result = (String[]) explicitInstall.invoke(installer, archive.getPath(), true);
        require("unchanged".equals(result[1]), "The explicit reinstall did not recover the package");
        requireReadOnlyCode(metadata(reloaded.get(0)));
    }

    private static void requireReadOnlyCode(ApplicationInfo info) {
        require(!new File(info.sourceDir).canWrite(), "Published APK base is writable");
        for (String path : info.splitSourceDirs) {
            require(!new File(path).canWrite(), "Published APK split is writable: " + path);
        }
    }

    private static void codeRootBoundary(File parent, Class<?> installerType) throws Exception {
        String original = System.getenv("ANDROID_DATA");
        File invalid = new File(parent, "file-as-app-root");
        Files.createDirectories(invalid.toPath());
        File appRoot = new File(invalid, "app");
        byte[] marker = new byte[]{11, 37, 59};
        Files.write(appRoot.toPath(), marker);
        try {
            android.system.Os.setenv("ANDROID_DATA", invalid.getPath(), true);
            try {
                method(installerType, "loadInstalled").invoke(null);
                throw new AssertionError("Registry scan accepted a file as its APK root");
            } catch (InvocationTargetException expected) {
                require(expected.getCause() instanceof SecurityException,
                        "Invalid APK root failed for the wrong reason: " + expected.getCause());
            }
            require(Arrays.equals(marker, Files.readAllBytes(appRoot.toPath())),
                    "Rejected APK root was modified");
        } finally {
            android.system.Os.setenv("ANDROID_DATA", original, true);
        }
    }

    /**
     * A bundletool APK set: toc.pb (BuildApksResult, bundletool's commands.proto) lists a
     * standalone variant below SDK 21 and a split variant from SDK 21, whose APKs are the
     * installed cluster. Its standalone APK is another base, so all of its APKs together are
     * not one install; the installer must take the split variant the device gets.
     */
    private static void bundletoolApkSet(File data, Map<String, byte[]> inputs, PackageManagerService pm,
            Object installer, Method install) throws Exception {
        byte[] base = pb(1, "base", 6, 1);  // ModuleMetadata: name, delivery_type INSTALL_TIME
        byte[] standalone = pb(1, pb(1, sdkTargeting(15, 21)),
                2, pb(1, base, 2, pb(2, "standalones/standalone.apk", 4, pb())));
        byte[] split = pb(1, pb(1, sdkTargeting(21, 15)), 2, pb(1, base,
                2, pb(2, "splits/base-master.apk", 3, pb(2, 1)),
                2, pb(2, "splits/base-core.apk", 3, pb(1, "core")),
                2, pb(2, "splits/base-entry.apk", 3, pb(1, "entry"))));
        Map<String, byte[]> files = new LinkedHashMap<>();
        files.put("toc.pb", pb(1, standalone, 1, split));
        files.put("standalones/standalone.apk", inputs.get("base-required"));
        files.put("splits/base-master.apk", inputs.get("base"));
        files.put("splits/base-core.apk", inputs.get("core"));
        files.put("splits/base-entry.apk", inputs.get("entry"));
        ApkPackage before = pm.get(PACKAGE);
        String[] result = (String[]) install.invoke(installer, cluster(data, "bundletool", files).getPath());
        require("unchanged".equals(result[1]) && pm.get(PACKAGE) == before,
                "The APK set's split variant was not the installed cluster");
        metadata(pm.get(PACKAGE));
    }

    /** SdkVersionTargeting: value {min {value}}, alternatives {min {value}}. */
    private static byte[] sdkTargeting(int min, int alternative) {
        return pb(1, pb(1, pb(1, min)), 2, pb(1, pb(1, alternative)));
    }

    /** A protobuf message from field, value pairs: an Integer is a varint, a String or byte[] length-delimited. */
    private static byte[] pb(Object... pairs) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        for (int i = 0; i < pairs.length; i += 2) {
            int field = (Integer) pairs[i];
            Object value = pairs[i + 1];
            if (value instanceof Integer) {
                varint(out, field << 3);
                varint(out, (Integer) value);
            } else {
                byte[] bytes = value instanceof String
                        ? ((String) value).getBytes(StandardCharsets.UTF_8) : (byte[]) value;
                varint(out, (field << 3) | 2);
                varint(out, bytes.length);
                out.write(bytes, 0, bytes.length);
            }
        }
        return out.toByteArray();
    }

    private static void varint(ByteArrayOutputStream out, long value) {
        while ((value & ~0x7fL) != 0) {
            out.write((int) ((value & 0x7f) | 0x80));
            value >>>= 7;
        }
        out.write((int) value);
    }

    private static String[] codeGenerations(File data) {
        String[] names = new File(data, "app").list();
        if (names == null) return new String[0];
        Arrays.sort(names);
        return names;
    }

    /** Real signed loose APKs, including unclassifiable input at an unchanged base path. */
    private static void looseCompanionFiltering(File parent, Map<String, byte[]> inputs) throws Exception {
        int firstCheck = checks;
        String originalData = System.getenv("ANDROID_DATA");
        File data = new File(parent, "loose-signed-device");
        File source = new File(data, "source");
        require(source.mkdirs(), "Could not create loose signed-split fixture");
        try {
            android.system.Os.setenv("ANDROID_DATA", data.getPath(), true);
            File base = new File(source, "base.apk");
            File core = new File(source, "split_z_core.apk");
            File entry = new File(source, "config.entry.apk");
            File foreign = new File(source, "split_foreign.apk");
            File foreignConfig = new File(source, "config.foreign.apk");
            Files.write(base.toPath(), inputs.get("base-signed"));
            Files.write(foreign.toPath(), inputs.get("foreign-incompatible-signed"));
            Files.write(foreignConfig.toPath(), inputs.get("foreign-incompatible-signed"));
            long baseLength = base.length(), baseTimestamp = base.lastModified();
            android.content.pm.Signature[] baseSigners = ApkPackage.verifySignatures(base.getPath());
            android.content.pm.Signature[] foreignSigners = ApkPackage.verifySignatures(foreign.getPath());
            require(baseSigners != null && foreignSigners != null
                            && !Arrays.equals(baseSigners, foreignSigners),
                    "Foreign loose fixture did not have a different verified signer");
            require("com.gesher.foreignsplit".equals(ApkPackage.packageName(foreign))
                            && "feature.core".equals(ApkPackage.splitName(foreign)),
                    "Foreign loose fixture was not a genuine other-package split");
            try (ZipFile zip = new ZipFile(foreign)) {
                require(zip.getEntry("lib/x86/libsplitprobe.so") != null,
                        "Foreign loose fixture lacked its unsupported native ABI");
            }

            PackageManagerService pm = new PackageManagerService(Collections.emptyList());
            field(PackageManagerService.class, "mPackageEventSender").set(pm,
                    (Consumer<android.content.Intent>) event -> {});
            Class<?> atmType = Class.forName("com.gesher.server.ActivityTaskManagerService");
            Object atm = construct(atmType, new Class<?>[]{PackageManagerService.class}, pm);
            Class<?> installerType = Class.forName("com.gesher.server.Installer");
            Object installer = construct(installerType,
                    new Class<?>[]{PackageManagerService.class, atmType, Map.class},
                    pm, atm, new LinkedHashMap<>());
            Method install = method(installerType, "install", String.class);

            // A readable ZIP without an APK manifest and a truncated genuine split
            // are both unknown owners. Neither may be silently treated as foreign.
            ByteArrayOutputStream malformedBytes = new ByteArrayOutputStream();
            try (ZipOutputStream zip = new ZipOutputStream(malformedBytes)) {
                zip.putNextEntry(new ZipEntry("assets/incomplete.txt"));
                zip.write(new byte[]{1, 2, 3}); zip.closeEntry();
            }
            Map<String, byte[]> malformed = new LinkedHashMap<>();
            malformed.put("missing manifest", malformedBytes.toByteArray());
            byte[] signedCore = inputs.get("core-signed");
            malformed.put("truncated split", Arrays.copyOf(signedCore, signedCore.length / 2));
            for (Map.Entry<String, byte[]> bad : malformed.entrySet()) {
                Files.write(core.toPath(), bad.getValue());
                rejectLooseInstall(data, base, null, pm, installer, install, IOException.class,
                        "Cannot parse installed APK", "first install with " + bad.getKey());
            }
            Files.delete(core.toPath());
            String[] result = (String[]) install.invoke(installer, base.getPath());
            require("installed".equals(result[1]) && pm.get(PACKAGE).hasVerifiedSigningIdentity()
                            && pm.get(PACKAGE).applicationInfo(0).splitNames == null
                            && pm.get("com.gesher.foreignsplit") == null,
                    "Foreign split signer/ABI affected a signed base-only installation");
            File marker = new File(pm.get(PACKAGE).dataDir(), "kept-loose-install-data.txt");
            byte[] keptData = "existing package data".getBytes(StandardCharsets.UTF_8);
            Files.write(marker.toPath(), keptData);
            int uid = pm.get(PACKAGE).uid();

            // Reach the real base-only source cache, then prove a new malformed
            // companion cannot turn the next request into a false 'unchanged'.
            Files.delete(foreign.toPath());
            Files.delete(foreignConfig.toPath());
            require(method(installerType, "recordedSource", File.class).invoke(installer, base) != null,
                    "Signed base-only fixture did not populate the unchanged-source cache");
            for (Map.Entry<String, byte[]> bad : malformed.entrySet()) {
                Files.write(core.toPath(), bad.getValue());
                rejectLooseInstall(data, base, marker, pm, installer, install, IOException.class,
                        "Cannot parse installed APK", "cached base with " + bad.getKey());
            }

            Files.write(core.toPath(), signedCore);
            Files.write(entry.toPath(), inputs.get("entry-signed"));
            Files.write(foreign.toPath(), inputs.get("foreign-incompatible-signed"));
            Files.write(foreignConfig.toPath(), inputs.get("foreign-incompatible-signed"));
            result = (String[]) install.invoke(installer, base.getPath());
            require("updated".equals(result[1]) && pm.get(PACKAGE).uid() == uid
                            && Arrays.equals(keptData, Files.readAllBytes(marker.toPath())),
                    "Adding genuine same-package splits lost package identity or data");
            loadFeature(metadata(pm.get(PACKAGE)));
            ApkPackage installed = pm.get(PACKAGE);
            result = (String[]) install.invoke(installer, base.getPath());
            require("unchanged".equals(result[1]) && pm.get(PACKAGE) == installed,
                    "Foreign neighboring splits changed an identical signed installation");

            for (Map.Entry<String, byte[]> bad : malformed.entrySet()) {
                Files.write(core.toPath(), bad.getValue());
                rejectLooseInstall(data, base, marker, pm, installer, install, IOException.class,
                        "Cannot parse installed APK", "installed split replaced by " + bad.getKey());
            }
            Files.write(core.toPath(), inputs.get("core-foreign-signer-signed"));
            rejectLooseInstall(data, base, marker, pm, installer, install, SecurityException.class,
                    "INSTALL_FAILED_BAD_SPLIT_SIGNATURE", "same package, different signer");
            Files.write(core.toPath(), inputs.get("core"));
            rejectLooseInstall(data, base, marker, pm, installer, install, SecurityException.class,
                    "INSTALL_FAILED_BAD_SPLIT_SIGNATURE", "same package, unsigned split");
            Files.write(core.toPath(), inputs.get("core-major-signed"));
            rejectLooseInstall(data, base, marker, pm, installer, install, IOException.class,
                    "Inconsistent installed split APK", "same package, different long version");
            Files.write(core.toPath(), inputs.get("core-foreign-abi-signed"));
            rejectLooseInstall(data, base, marker, pm, installer, install, IllegalArgumentException.class,
                    "INSTALL_FAILED_NO_MATCHING_ABIS", "same package, unsupported native ABI");
            Files.write(core.toPath(), inputs.get("base-signed"));
            rejectLooseInstall(data, base, marker, pm, installer, install, IOException.class,
                    "Not a split APK", "same-package base disguised as a split");
            Files.write(core.toPath(), signedCore);
            File duplicate = new File(source, "config.duplicate.apk");
            Files.write(duplicate.toPath(), signedCore);
            rejectLooseInstall(data, base, marker, pm, installer, install, IOException.class,
                    "Conflicting split filenames", "duplicate manifest split name");
            Files.delete(duplicate.toPath());
            result = (String[]) install.invoke(installer, base.getPath());
            require("unchanged".equals(result[1]) && pm.get(PACKAGE) == installed
                            && pm.get(PACKAGE).uid() == uid
                            && Arrays.equals(keptData, Files.readAllBytes(marker.toPath())),
                    "Restoring the genuine split did not recover the unchanged installation");
            require(base.length() == baseLength && base.lastModified() == baseTimestamp,
                    "Loose companion regressions accidentally changed the cached base source");
            System.out.println("SplitPackageContractTest loose companions passed: "
                    + (checks - firstCheck) + " checks");
        } finally {
            android.system.Os.setenv("ANDROID_DATA", originalData, true);
        }
    }

    private static byte[] optionalFile(File file) throws IOException {
        return file.isFile() ? Files.readAllBytes(file.toPath()) : null;
    }

    private static void rejectLooseInstall(File data, File base, File marker,
            PackageManagerService pm, Object installer, Method install, Class<?> error,
            String message, String reason) throws Exception {
        ApkPackage before = pm.get(PACKAGE);
        File registry = new File(data, "system/packages.list");
        File sources = new File(data, "system/install-sources.list");
        byte[] oldRegistry = optionalFile(registry), oldSources = optionalFile(sources);
        byte[] oldData = marker == null ? null : Files.readAllBytes(marker.toPath());
        String[] generations = codeGenerations(data);
        try {
            install.invoke(installer, base.getPath());
            throw new AssertionError("Loose installation accepted " + reason);
        } catch (InvocationTargetException rejected) {
            Throwable cause = rejected.getCause();
            require(error.isInstance(cause) && cause.getMessage() != null
                            && cause.getMessage().contains(message),
                    "Loose installation failed for the wrong reason (" + reason + "): " + cause);
        }
        require(pm.get(PACKAGE) == before && Arrays.equals(oldRegistry, optionalFile(registry))
                        && Arrays.equals(oldSources, optionalFile(sources)),
                "Rejected loose installation changed published identity/registry/source cache: " + reason);
        require(Arrays.equals(generations, codeGenerations(data)),
                "Rejected loose installation left a partial code generation: " + reason);
        require(marker == null || Arrays.equals(oldData, Files.readAllBytes(marker.toPath())),
                "Rejected loose installation changed existing package data: " + reason);
    }

    /** Real filesystem additions/replacements at the exact cached base APK path. */
    private static void cachedSourceUpdates(File parent, Map<String, byte[]> inputs) throws Exception {
        File data = new File(parent, "cached-source-device");
        File source = new File(data, "source");
        require(source.mkdirs(), "Could not create cached-source fixture");
        android.system.Os.setenv("ANDROID_DATA", data.getPath(), true);
        File base = new File(source, "base.apk");
        File core = new File(source, "split_z_core.apk");
        File entry = new File(source, "split_a_entry.apk");
        Files.write(base.toPath(), inputs.get("base"));
        long baseTimestamp = base.lastModified();
        long baseLength = base.length();
        PackageManagerService pm = new PackageManagerService(Collections.emptyList());
        field(PackageManagerService.class, "mPackageEventSender").set(pm,
                (Consumer<android.content.Intent>) event -> {});
        Class<?> atmType = Class.forName("com.gesher.server.ActivityTaskManagerService");
        Object atm = construct(atmType, new Class<?>[]{PackageManagerService.class}, pm);
        Class<?> installerType = Class.forName("com.gesher.server.Installer");
        Object installer = construct(installerType, new Class<?>[]{PackageManagerService.class, atmType, Map.class},
                pm, atm, new LinkedHashMap<>());
        Method install = method(installerType, "install", String.class);
        String[] result = (String[]) install.invoke(installer, base.getPath());
        require("installed".equals(result[1]) && pm.get(PACKAGE).applicationInfo(0).splitNames == null,
                "Base-only source was not initially installed without features");
        require(new File(data, "system/install-sources.list").isFile(), "Source cache was not populated");

        Files.write(core.toPath(), inputs.get("core"));
        result = (String[]) install.invoke(installer, base.getPath());
        require("updated".equals(result[1]) && Arrays.equals(
                pm.get(PACKAGE).applicationInfo(0).splitNames, new String[]{"feature.core"}),
                "Source cache hid a new feature beside an unchanged base");
        Files.write(entry.toPath(), inputs.get("entry"));
        result = (String[]) install.invoke(installer, base.getPath());
        require("updated".equals(result[1]), "Source cache hid a second feature addition");
        loadFeature(metadata(pm.get(PACKAGE)));
        String beforePath = result[2];
        result = (String[]) install.invoke(installer, base.getPath());
        require("unchanged".equals(result[1]) && beforePath.equals(result[2]),
                "Validated identical split input unnecessarily replaced its code generation");

        Files.write(entry.toPath(), inputs.get("entry-revised"));
        result = (String[]) install.invoke(installer, base.getPath());
        require("updated".equals(result[1]) && !beforePath.equals(result[2])
                && Arrays.equals(pm.get(PACKAGE).packageInfo(0).splitRevisionCodes, new int[]{0, 7}),
                "Source cache hid a valid same-path feature replacement");
        loadFeature(metadata(pm.get(PACKAGE)));

        ApkPackage before = pm.get(PACKAGE);
        byte[] registry = Files.readAllBytes(new File(data, "system/packages.list").toPath());
        String[] generations = codeGenerations(data);
        Files.write(core.toPath(), inputs.get("core-major"));
        try {
            install.invoke(installer, base.getPath());
            throw new AssertionError("Cached base bypassed validation of an invalid replacement split");
        } catch (InvocationTargetException expected) {
            require(expected.getCause() instanceof IOException,
                    "Invalid cached-source split failed outside cluster validation");
        }
        require(pm.get(PACKAGE) == before && Arrays.equals(registry,
                Files.readAllBytes(new File(data, "system/packages.list").toPath())),
                "Invalid cached-source update replaced the published package or registry");
        require(Arrays.equals(generations, codeGenerations(data)),
                "Invalid cached-source update left a partial code generation");
        Files.write(core.toPath(), inputs.get("core"));
        result = (String[]) install.invoke(installer, base.getPath());
        require("unchanged".equals(result[1]), "Restoring the installed feature did not recover");
        metadata(pm.get(PACKAGE));
        require(base.length() == baseLength && base.lastModified() == baseTimestamp,
                "Cache regression accidentally modified the base source");
        // Another app's split beside the base (a shared Downloads folder) is not a companion.
        File unrelated = new File(source, "config.unrelated.apk");
        Files.write(unrelated.toPath(), inputs.get("foreign"));
        result = (String[]) install.invoke(installer, base.getPath());
        require("unchanged".equals(result[1]), "Another package's split beside the base joined its install");
        metadata(pm.get(PACKAGE));
        Files.delete(unrelated.toPath());

        Files.delete(core.toPath());
        Files.delete(entry.toPath());
        require(method(installerType, "recordedSource", File.class).invoke(installer, base) == null,
                "A cached source with no companions skipped the installed split inventory");
        result = (String[]) install.invoke(installer, base.getPath());
        require("unchanged".equals(result[1]),
                "Opening the same lone base stopped preserving its installed feature set");
        metadata(pm.get(PACKAGE));

        // Full session metadata is explicit even when there are no sidecars:
        // it describes a complete set and discards unspecified optional splits.
        Class<?> metadataType = Class.forName("com.gesher.server.InstallSessionMetadata");
        Object sessionMetadata = construct(metadataType, new Class<?>[]{File.class}, source);
        Class<?> sourceType = Class.forName("com.gesher.server.PackageInstallSource");
        Method fullInstall = method(installerType, "install", String.class, metadataType, sourceType);
        result = (String[]) fullInstall.invoke(installer, base.getPath(), sessionMetadata, null);
        require("updated".equals(result[1]) && pm.get(PACKAGE).applicationInfo(0).splitNames == null
                && pm.getProviderInfo(new ComponentName(PACKAGE, PACKAGE + ".FeatureProvider"), 0, 0) == null
                && pm.getActivityInfo(new ComponentName(PACKAGE, PACKAGE + ".FeatureActivity"), 0, 0) == null,
                "Full installation retained optional split code or components from its predecessor");

        Files.write(core.toPath(), inputs.get("core"));
        Files.write(entry.toPath(), inputs.get("entry"));
        result = (String[]) install.invoke(installer, base.getPath());
        require("updated".equals(result[1]), "Feature set could not be installed after full replacement");
        metadata(pm.get(PACKAGE));
        result = (String[]) install.invoke(installer, cluster(data, "base-only-full",
                Collections.singletonMap("base.apk", inputs.get("base"))).getPath());
        require("updated".equals(result[1]) && pm.get(PACKAGE).applicationInfo(0).splitNames == null,
                "A complete base-only archive accidentally inherited old optional splits");

        // A base that explicitly requires split types may not be published without
        // those types, even when no uses-split dependency makes parsing itself fail.
        Files.write(base.toPath(), inputs.get("base-required"));
        Files.write(core.toPath(), inputs.get("core-typed"));
        result = (String[]) fullInstall.invoke(installer, base.getPath(), sessionMetadata, null);
        require("updated".equals(result[1]), "Complete required-split set was not installed");
        loadFeature(metadata(pm.get(PACKAGE)));
        Files.delete(core.toPath());
        Files.delete(entry.toPath());
        result = (String[]) install.invoke(installer, base.getPath());
        require("unchanged".equals(result[1]), "Raw required base lost its working split set");
        before = pm.get(PACKAGE);
        registry = Files.readAllBytes(new File(data, "system/packages.list").toPath());
        generations = codeGenerations(data);
        for (String mode : new String[]{"full-session", "archive-without-types", "archive-without-splits"}) {
            try {
                if (mode.equals("full-session")) {
                    fullInstall.invoke(installer, base.getPath(), sessionMetadata, null);
                } else {
                    Map<String, byte[]> incomplete = new LinkedHashMap<>();
                    incomplete.put("base.apk", inputs.get("base-required"));
                    if (mode.equals("archive-without-types")) {
                        incomplete.put("split_z_core.apk", inputs.get("core"));
                    }
                    install.invoke(installer, cluster(data, mode, incomplete).getPath());
                }
                throw new AssertionError("Required split set was silently discarded: " + mode);
            } catch (InvocationTargetException expected) {
                require(expected.getCause() instanceof PackageParser.PackageParserException
                        && ((PackageParser.PackageParserException) expected.getCause()).error
                                == PackageManager.INSTALL_FAILED_MISSING_SPLIT
                        && expected.getCause().getMessage().startsWith("INSTALL_FAILED_MISSING_SPLIT:"),
                        "Incomplete required split set failed outside required-split validation: " + mode);
            }
            require(pm.get(PACKAGE) == before && Arrays.equals(registry,
                    Files.readAllBytes(new File(data, "system/packages.list").toPath()))
                    && Arrays.equals(generations, codeGenerations(data)),
                    "Missing required split changed package state or leaked staging files: " + mode);
        }
        loadFeature(metadata(pm.get(PACKAGE)));
        missingSplitSession(data, inputs.get("base-required-signed"), pm, atm, installer);
    }

    /** Real signed session input must preserve the validation category in its callback. */
    private static void missingSplitSession(File data, byte[] base,
            PackageManagerService pm, Object atm, Object installer) throws Exception {
        Class<?> serviceType = Class.forName("com.gesher.server.PackageInstallerService");
        Class<?> consentType = Class.forName(serviceType.getName() + "$Consent");
        Class<?> transportType = Class.forName("com.gesher.server.InstallFileBridge$Transport");
        Object consent = Proxy.newProxyInstance(consentType.getClassLoader(),
                new Class<?>[]{consentType}, (proxy, called, values) -> true);
        Object transport = Proxy.newProxyInstance(transportType.getClassLoader(),
                new Class<?>[]{transportType}, (proxy, called, values) -> {
                    if (called.getName().equals("create")) {
                        return android.os.ParcelFileDescriptor.createSocketPair();
                    }
                    ((android.os.ParcelFileDescriptor) values[0]).close();
                    return null;
                });
        List<Runnable> jobs = new ArrayList<>();
        android.content.pm.IPackageInstaller service = (android.content.pm.IPackageInstaller)
                construct(serviceType, new Class<?>[]{PackageManagerService.class,
                        Executor.class, consentType, Supplier.class, transportType},
                        pm, (Executor) jobs::add, consent, (Supplier<String>) () -> "android", transport);
        method(serviceType, "attach", atm.getClass(), installer.getClass()).invoke(service, atm, installer);
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(
                PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.appPackageName = PACKAGE;
        int id = service.createSession(params, "android", null, 0);
        PackageInstaller.Session session = new PackageInstaller.Session(service.openSession(id));
        try (OutputStream out = session.openWrite("base.apk", 0, base.length)) {
            out.write(base);
            session.fsync(out);
        }
        ApkPackage before = pm.get(PACKAGE);
        byte[] registry = Files.readAllBytes(new File(data, "system/packages.list").toPath());
        String[] generations = codeGenerations(data);
        AtomicReference<android.content.Intent> result = new AtomicReference<>();
        AtomicInteger callbacks = new AtomicInteger();
        android.content.IntentSender receiver = new android.content.IntentSender(
                (android.content.IIntentSender) new android.content.IIntentSender.Stub() {
                    @Override public void send(int code, android.content.Intent intent, String type,
                            android.os.IBinder token, android.content.IIntentReceiver finished,
                            String permission, android.os.Bundle options) {
                        callbacks.incrementAndGet();
                        result.set(intent);
                    }
                });
        session.commit(receiver);
        require(result.get() == null && jobs.size() == 1,
                "Missing-split session completion was not queued through the installer");
        jobs.remove(0).run();
        android.content.Intent status = result.get();
        require(callbacks.get() == 1 && status != null
                        && status.getIntExtra(PackageInstaller.EXTRA_STATUS, -1)
                                == PackageInstaller.STATUS_FAILURE_INCOMPATIBLE
                        && status.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1) == id
                        && PACKAGE.equals(status.getStringExtra(PackageInstaller.EXTRA_PACKAGE_NAME))
                        && status.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE)
                                .startsWith("INSTALL_FAILED_MISSING_SPLIT:"),
                "Missing required split was reported as a storage error or lost callback identity");
        require(pm.get(PACKAGE) == before && Arrays.equals(registry,
                        Files.readAllBytes(new File(data, "system/packages.list").toPath()))
                        && Arrays.equals(generations, codeGenerations(data)),
                "Failed missing-split session altered the installed package or its code generations");
        require(service.getSessionInfo(id) == null && jobs.isEmpty(),
                "Failed missing-split session did not retire exactly once");
    }

    private static void inheritedSplitSessions(File parent, Map<String, byte[]> inputs) throws Exception {
        String original = System.getenv("ANDROID_DATA");
        File data = new File(parent, "inherit-session-device");
        require(data.mkdir(), "Could not create inherited split fixture device");
        android.system.Os.setenv("ANDROID_DATA", data.getPath(), true);
        try {
            InheritedSessions fixture = new InheritedSessions(data);
            final int full = PackageInstaller.SessionParams.MODE_FULL_INSTALL;
            final int inherit = PackageInstaller.SessionParams.MODE_INHERIT_EXISTING;
            final int success = PackageInstaller.STATUS_SUCCESS;
            final int invalid = PackageInstaller.STATUS_FAILURE_INVALID;

            int missing = fixture.create(inherit, PACKAGE);
            stage(fixture.open(missing), "base", inputs.get("base-signed"));
            fixture.commit(missing, invalid);
            require(fixture.pm.get(PACKAGE) == null && fixture.prompts == 0,
                    "An inherit session without an installed target was treated as a fresh install");

            int initial = fixture.create(full, PACKAGE);
            stage(fixture.open(initial), "stream-base", inputs.get("base-signed"));
            stage(fixture.open(initial), "stream-base.dm", splitDexMetadata());
            fixture.commit(initial, success);
            ApkPackage baseOnly = fixture.pm.get(PACKAGE);
            require(baseOnly.applicationInfo(0).splitSourceDirs == null,
                    "Base-only fixture unexpectedly published split paths");
            int addFirstSplit = fixture.create(inherit, PACKAGE);
            stage(fixture.open(addFirstSplit), "stream-core", inputs.get("core-signed"));
            fixture.commit(addFirstSplit, success);
            ApkPackage first = fixture.pm.get(PACKAGE);
            ApplicationInfo firstInfo = first.applicationInfo(0);
            require(first.uid() == baseOnly.uid()
                            && Arrays.equals(firstInfo.splitNames, new String[]{"feature.core"}),
                    "First inherited split did not preserve the base-only package identity");
            File saved = new File(firstInfo.dataDir, "inherited-session-state");
            Files.writeString(saved.toPath(), "keep me");

            int add = fixture.create(inherit, PACKAGE);
            PackageInstaller.Session addSession = fixture.open(add);
            require(fixture.service.getSessionInfo(add).getMode() == inherit,
                    "SessionInfo did not expose the requested inherit mode");
            stage(addSession, "apks", inputs.get("entry-signed"));
            stage(addSession, "apks.dm", splitDexMetadata());
            require(fixture.service.openSession(add).fetchPackageNames().equals(Collections.singletonList(PACKAGE)),
                    "A staged split failed to resolve its manifest package without a staged base");
            fixture.commit(add, success);
            ApplicationInfo added = fixture.pm.get(PACKAGE).applicationInfo(0);
            require(Arrays.equals(added.splitNames, new String[]{"feature.core", "feature.entry"})
                            && !added.sourceDir.equals(firstInfo.sourceDir),
                    "Feature addition did not carry forward the old base and feature core");
            require(Arrays.equals(Files.readAllBytes(new File(added.sourceDir).toPath()), inputs.get("base-signed"))
                            && Arrays.equals(Files.readAllBytes(new File(added.splitSourceDirs[0]).toPath()),
                                    inputs.get("core-signed")),
                    "Inherited APK contents differed from the installed generation");
            File addedCode = new File(added.sourceDir).getParentFile();
            require(new File(addedCode, "base.dm").isFile()
                            && new File(addedCode, "split_feature.entry.dm").isFile(),
                    "Staged and inherited dex metadata did not follow their APKs");
            loadFeature(added);

            int replace = fixture.create(inherit, PACKAGE);
            stage(fixture.open(replace), "new-feature-bytes", inputs.get("entry-revised-signed"));
            fixture.commit(replace, success);
            ApkPackage revised = fixture.pm.get(PACKAGE);
            ApplicationInfo revisedInfo = revised.applicationInfo(0);
            require(Arrays.equals(revised.packageInfo(0).splitRevisionCodes, new int[]{0, 7})
                            && !revisedInfo.splitSourceDirs[1].equals(added.splitSourceDirs[1])
                            && Arrays.equals(Files.readAllBytes(new File(revisedInfo.splitSourceDirs[1]).toPath()),
                                    inputs.get("entry-revised-signed")),
                    "Replacement was selected by staging filename instead of manifest split name");
            require(!new File(new File(revisedInfo.sourceDir).getParentFile(), "split_feature.entry.dm").exists(),
                    "Replaced APK inherited a stale dex metadata sidecar");
            loadFeature(revisedInfo);

            int wrongRevision = PackageManager.installStatusToPublicStatus(PackageManager.INSTALL_FAILED_VERSION_DOWNGRADE);
            for (String incompatible : new String[]{"foreign-signed", "core-major-signed", "core-foreign-signer-signed",
                    "entry-signed", "core-foreign-abi-signed"}) {
                int attempt = fixture.create(inherit, PACKAGE);
                stage(fixture.open(attempt), "staged", inputs.get(incompatible));
                int expected = incompatible.equals("entry-signed") ? wrongRevision
                        : incompatible.equals("core-foreign-abi-signed")
                                  ? PackageInstaller.STATUS_FAILURE_INCOMPATIBLE : invalid;
                fixture.rejectUpdate(attempt, expected);
            }
            for (String inconsistent : new String[]{"foreign-signed", "core-major-signed",
                    "core-foreign-signer-signed", "core"}) {
                int mixed = fixture.create(inherit, PACKAGE);
                PackageInstaller.Session mixedSession = fixture.open(mixed);
                stage(mixedSession, "first", inputs.get("entry-revised-signed"));
                stage(mixedSession, "second", inputs.get(inconsistent));
                int beforePrompts = fixture.prompts;
                fixture.rejectUpdate(mixed, invalid);
                require(fixture.prompts == beforePrompts,
                        "Mixed inherited APK set reached consent: " + inconsistent);
            }
            int duplicate = fixture.create(inherit, PACKAGE);
            stage(fixture.open(duplicate), "first", inputs.get("entry-revised-signed"));
            stage(fixture.open(duplicate), "second", inputs.get("entry-revised-signed"));
            fixture.rejectUpdate(duplicate, invalid);

            int absent = fixture.create(inherit, PACKAGE);
            fixture.open(absent).removeSplit("feature.absent");
            fixture.rejectUpdate(absent, invalid);

            int removeDependency = fixture.create(inherit, PACKAGE);
            fixture.open(removeDependency).removeSplit("feature.core");
            fixture.rejectUpdate(removeDependency, invalid);

            int remove = fixture.create(inherit, PACKAGE);
            PackageInstaller.Session removal = fixture.open(remove);
            fixture.caller.set("foreign.application");
            try {
                removal.removeSplit("feature.entry");
                throw new AssertionError("Foreign caller marked a split for removal");
            } catch (SecurityException expected) { checks++; }
            fixture.caller.set("android");
            try {
                removal.removeSplit("../feature.entry");
                throw new AssertionError("Split removal escaped the session directory");
            } catch (IllegalArgumentException expected) { checks++; }
            try {
                removal.openWrite("feature.core.removed", 0, 0);
                throw new AssertionError("A writable FD created a removal marker");
            } catch (IllegalArgumentException expected) { checks++; }
            removal.removeSplit("feature.entry");
            removal.removeSplit("feature.entry");
            require(Arrays.equals(removal.getNames(), new String[]{"feature.entry.removed"}),
                    "A repeated removal request did not remain one marker");
            fixture.allow = false;
            fixture.rejectUpdate(remove, PackageInstaller.STATUS_FAILURE_ABORTED);
            fixture.allow = true;

            int storageFailure = fixture.create(inherit, PACKAGE);
            fixture.open(storageFailure).removeSplit("feature.entry");
            File blockedTemp = new File(data, "system/packages.list.tmp");
            require(blockedTemp.mkdir(), "Could not inject registry write failure");
            try {
                fixture.rejectUpdate(storageFailure, PackageInstaller.STATUS_FAILURE_STORAGE);
            } finally {
                require(blockedTemp.delete(), "Registry failure injection leaked");
            }

            int eventuallyRemoved = fixture.create(inherit, PACKAGE);
            fixture.open(eventuallyRemoved).removeSplit("feature.entry");
            fixture.commit(eventuallyRemoved, success);
            require(Arrays.equals(fixture.pm.get(PACKAGE).applicationInfo(0).splitNames, new String[]{"feature.core"})
                            && fixture.pm.getActivityInfo(new ComponentName(PACKAGE, PACKAGE + ".FeatureActivity"),
                                    0, 0) == null,
                    "Removal-only session kept feature code or registered feature components");
            require("keep me".equals(Files.readString(saved.toPath()))
                            && firstInfo.uid == fixture.pm.get(PACKAGE).uid(),
                    "Split removal replaced app data or its identity");
            @SuppressWarnings("unchecked")
            List<ApkPackage> reloaded = (List<ApkPackage>) method(fixture.installer.getClass(), "loadInstalled").invoke(null);
            require(reloaded.size() == 1 && Arrays.equals(reloaded.get(0).applicationInfo(0).splitNames,
                            new String[]{"feature.core"})
                            && fixture.pm.get(PACKAGE).apkPath.equals(reloaded.get(0).apkPath),
                    "Split removal failed to survive a fresh registry load");

            int stale = fixture.create(inherit, PACKAGE);
            stage(fixture.open(stale), "entry", inputs.get("entry-revised-signed"));
            int required = fixture.create(full, PACKAGE);
            stage(fixture.open(required), "base", inputs.get("base-required-signed"));
            stage(fixture.open(required), "core", inputs.get("core-typed-signed"));
            fixture.duringConsent = () -> fixture.commit(required, success);
            fixture.commit(stale, PackageInstaller.STATUS_FAILURE_BLOCKED);
            require(Arrays.equals(fixture.pm.get(PACKAGE).applicationInfo(0).splitNames, new String[]{"feature.core"}),
                    "Stale approval changed the concurrently published split set");
            int removeRequired = fixture.create(inherit, PACKAGE);
            fixture.open(removeRequired).removeSplit("feature.core");
            fixture.rejectUpdate(removeRequired, PackageInstaller.STATUS_FAILURE_INCOMPATIBLE);
        } finally {
            android.system.Os.setenv("ANDROID_DATA", original, true);
        }
    }

    private static byte[] splitDexMetadata() throws IOException {
        java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
        try (ZipOutputStream output = new ZipOutputStream(bytes)) {
            output.putNextEntry(new ZipEntry("manifest.json"));
            output.write(("{\"packageName\":\"" + PACKAGE + "\",\"versionCode\":1}")
                    .getBytes(java.nio.charset.StandardCharsets.UTF_8));
            output.closeEntry();
        }
        return bytes.toByteArray();
    }

    private static void stage(PackageInstaller.Session session, String name, byte[] bytes) throws IOException {
        try (OutputStream output = session.openWrite(name, 0, bytes.length)) {
            output.write(bytes);
            session.fsync(output);
        }
    }

    private interface ConsentChange { void run() throws Exception; }

    private static final class InheritedSessions {
        final File data;
        final PackageManagerService pm = new PackageManagerService(Collections.emptyList());
        final Object installer;
        final android.content.pm.IPackageInstaller service;
        final List<Runnable> jobs = new ArrayList<>();
        final AtomicReference<String> caller = new AtomicReference<>("android");
        boolean allow = true;
        int prompts;
        ConsentChange duringConsent;

        InheritedSessions(File data) throws Exception {
            this.data = data;
            field(PackageManagerService.class, "mPackageEventSender").set(pm, (Consumer<android.content.Intent>) event -> {});
            Class<?> atmType = Class.forName("com.gesher.server.ActivityTaskManagerService");
            Object atm = construct(atmType, new Class<?>[]{PackageManagerService.class}, pm);
            Class<?> installerType = Class.forName("com.gesher.server.Installer");
            installer = construct(installerType, new Class<?>[]{PackageManagerService.class, atmType, Map.class},
                    pm, atm, new LinkedHashMap<>());
            Class<?> serviceType = Class.forName("com.gesher.server.PackageInstallerService");
            Class<?> consentType = Class.forName(serviceType.getName() + "$Consent");
            Class<?> transportType = Class.forName("com.gesher.server.InstallFileBridge$Transport");
            Object consent = Proxy.newProxyInstance(consentType.getClassLoader(),
                    new Class<?>[]{consentType}, (proxy, called, values) -> {
                        require(PACKAGE.equals(values[1]) && Long.valueOf(1).equals(values[2]),
                                "Consent did not describe the package and inherited version");
                        prompts++;
                        ConsentChange change = duringConsent;
                        duringConsent = null;
                        if (change != null) change.run();
                        return allow;
                    });
            Object transport = Proxy.newProxyInstance(transportType.getClassLoader(),
                    new Class<?>[]{transportType}, (proxy, called, values) -> {
                        if (called.getName().equals("create")) {
                            return android.os.ParcelFileDescriptor.createSocketPair();
                        }
                        ((android.os.ParcelFileDescriptor) values[0]).close();
                        return null;
                    });
            service = (android.content.pm.IPackageInstaller) construct(serviceType,
                    new Class<?>[]{PackageManagerService.class, Executor.class, consentType, Supplier.class,
                            transportType}, pm, (Executor) jobs::add, consent, (Supplier<String>) caller::get, transport);
            method(serviceType, "attach", atmType, installerType).invoke(service, atm, installer);
        }

        int create(int mode, String target) throws Exception {
            PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(mode);
            params.setAppPackageName(target);
            return service.createSession(params, caller.get(), null, 0);
        }

        PackageInstaller.Session open(int id) throws Exception {
            return new PackageInstaller.Session(service.openSession(id));
        }

        void commit(int id, int expected) throws Exception {
            AtomicReference<android.content.Intent> result = new AtomicReference<>();
            AtomicInteger callbacks = new AtomicInteger();
            android.content.IntentSender receiver = new android.content.IntentSender(
                    (android.content.IIntentSender) new android.content.IIntentSender.Stub() {
                        @Override public void send(int code, android.content.Intent intent, String type,
                                android.os.IBinder token, android.content.IIntentReceiver finished,
                                String permission, android.os.Bundle options) {
                            callbacks.incrementAndGet();
                            result.set(intent);
                        }
                    });
            open(id).commit(receiver);
            require(result.get() == null && jobs.size() == 1, "Inherited session commit was not queued");
            jobs.remove(0).run();
            android.content.Intent intent = result.get();
            require(callbacks.get() == 1 && intent != null
                            && intent.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1) == id
                            && intent.getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == expected,
                    "Unexpected inherited session result for " + id + " (expected " + expected + "): "
                            + (intent == null ? null : intent.getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                                    + " " + intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE)));
            require(service.getSessionInfo(id) == null && jobs.isEmpty(),
                    "Completed inherited session did not retire");
        }

        void rejectUpdate(int id, int expected) throws Exception {
            PathSnapshot before = new PathSnapshot(data);
            ApkPackage installed = pm.get(PACKAGE);
            commit(id, expected);
            require(pm.get(PACKAGE) == installed && before.unchanged(data),
                    "Failed inherited update changed its published package, registry or code generations");
        }
    }

    private static final class PathSnapshot {
        private final byte[] registry;
        private final String[] generations;
        PathSnapshot(File data) throws IOException {
            registry = Files.readAllBytes(new File(data, "system/packages.list").toPath());
            generations = codeGenerations(data);
        }
        boolean unchanged(File data) throws IOException {
            return Arrays.equals(registry, Files.readAllBytes(new File(data, "system/packages.list").toPath()))
                    && Arrays.equals(generations, codeGenerations(data));
        }
    }

    private static void invalidUpdates(File data, Map<String, byte[]> inputs, Map<String, byte[]> good,
            PackageManagerService pm, Object installer, Method install) throws Exception {
        byte[] registry = Files.readAllBytes(new File(data, "system/packages.list").toPath());
        ApkPackage before = pm.get(PACKAGE);
        for (String bad : new String[]{"missing-dependency", "duplicate", "duplicate-leaf", "multiple-bases", "foreign", "core-major"}) {
            Map<String, byte[]> files = new LinkedHashMap<>(good);
            if (bad.equals("missing-dependency")) files.remove("split_z_core.apk");
            else if (bad.equals("duplicate")) files.put("split_duplicate.apk", inputs.get("core"));
            else if (bad.equals("duplicate-leaf")) files.put("nested/base.apk", inputs.get("base"));
            else if (bad.equals("multiple-bases")) files.put("another.apk", inputs.get("base"));
            else files.put("split_z_core.apk", inputs.get(bad));
            try {
                install.invoke(installer, cluster(data, bad, files).getPath());
                throw new AssertionError("Invalid split set replaced working install: " + bad);
            } catch (InvocationTargetException expected) {
                require(expected.getCause() instanceof Exception, "Wrong invalid-cluster failure: " + bad);
            }
            require(pm.get(PACKAGE) == before && Arrays.equals(registry,
                    Files.readAllBytes(new File(data, "system/packages.list").toPath())),
                    "Invalid split set changed published package/registry: " + bad);
            File[] generations = new File(data, "app").listFiles();
            require(generations != null && generations.length == 1,
                    "Invalid split set left a partial code generation: " + bad);
        }
    }
}
