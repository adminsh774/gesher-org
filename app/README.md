# gesher-app: the app driver

`gesher-app <app.apk>` starts an Android app and drives its launcher
Activity through attach, create, start and resume on a main `Looper`,
headless, then exits with code 0. It is the driver of
[0012](../docs/decisions/0012-headless-framework.md) and step 7 of
[the framework natives plan](../docs/framework-natives.md). It does what
Ravenwood's `RavenwoodAppDriver` and `RavenwoodActivityDriver`
(`frameworks/base/ravenwood/junit-impl-src/android/app`) do for host tests,
on Android's own runtime and framework.jar instead of a JVM and hoststubgen.

```
dalvikvm -Xbootclasspath:core-oj.jar:core-libart.jar:core-icu4j.jar:framework.jar:gesher-app.jar \
  -Xusejit:false com.gesher.app.Main [options] app.apk
```

Options: `--build-prop FILE` (default `$ANDROID_ROOT/build.prop`),
`--framework-res FILE` (default `$ANDROID_ROOT/framework/framework-res.apk`),
`--activity CLASS` (default: the MAIN/LAUNCHER activity), `--data-dir DIR`
(default `$ANDROID_DATA/data/<package>`), `--strict-services` (see below),
`--system-server` (an app process attached to a system server process, the
framework's way, below; the Gesher device, a persistent system server that
starts app processes itself, is `com.gesher.app.Launcher`'s, further below),
`--ez KEY true|false` (a boolean extra in the launch
intent, as `am start --ez`; with `--system-server`), `--keep-task` (with
`--system-server`: the launcher does not remove the task once the activity is
idle; the run ends when the app's last activity finishes), `--window` /
`--hidden-window` (the Activity's UI in a Win32 window, drawn by hwui, until
the window is closed; hidden: off the desktop, for tests; `--display WxH[@DPI]`,
default 400x800@160; docs/graphics.md, ADR 0029).
On Windows, `tools/package/gesher-app.cmd` sets up the directories and the
boot class path and runs it.

`gesher-app apk-icon <app.apk>` (`Launcher` -> `AppShell.apkIcon`) is what the
`.apk` icon handler (`compat/shell/gesher_shellext.cc`) runs, in the
background through `gesher-launch.exe`, for an APK it has no icon of: the
app's launcher icon is drawn as for its Start menu shortcut (`AppIcon`, the
framework's drawables, adaptive icons included) without installing the app or
starting the device, written to
`%LOCALAPPDATA%\Gesher\data\system\apk-icons\<size>-<time>.ico`, recorded in
`apk-icons.list` (a file that is no APK, or has no drawable icon, is recorded
with `gesher.ico`, so it is not tried again until it changes; so is
framework-res.apk, the platform package `android`, which is no app), and the shell
is told the file changed. Each run appends a line to
`%LOCALAPPDATA%\Gesher\logs\apk-icons.log`.

## Where it runs from

`gesher-app.jar` goes on the **boot class path, after framework.jar**. The
driver's core, `android.app.GesherAppDriver`, is in `android.app` for
ActivityThread's package-private API (`AppBindData`, `LoadedApk`'s
constructor, `ContextImpl.createActivityContext`, `Instrumentation.basicInit`,
`Activity.attach` and `perform*`), as Ravenwood's drivers are; package access
needs the same class loader as framework.jar. Being on the boot class path
also exempts its reflection (a few private fields) from hidden-API checks.
It goes after framework.jar because it also carries placeholders for classes
framework.jar lacks (below), which must never shadow real ones.

## What it does

`com.gesher.app.Main`, on the main thread:

0. `Digests.install()` (which also gives an X.509 CertificateFactory over
   libcore's `X509CertImpl`, for the network security config): the JCA
   providers that exist on Gesher's boot class
   path (libcore's list names Conscrypt and BouncyCastle, which are not
   there yet), and SHA-1, SHA-256 and MD5 digests, which the framework needs
   from its first steps.
1. `System.loadLibrary("android_runtime")`: the framework's natives, a builtin
   library on Windows.
2. Loads the build.prop (`app/build.prop`, android-16.0.0_r4's
   `BP4A.251205.006`, SDK 36) into `SystemProperties`, before anything
   initializes `android.os.Build`. Build.MANUFACTURER and Build.MODEL are
   the PC's own, from SMBIOS, set when the property area is created; the
   brand and fingerprint are Gesher's ([device-identity.md](../docs/device-identity.md)).
3. `Looper.prepareMainLooper()`.
4. `AssetManager.createSystemAssetsInZygoteLocked(false, <framework-res.apk>)`:
   the system assets, from `$ANDROID_ROOT`'s copy. AssetManager's own path,
   `/system/framework/framework-res.apk`, is a path on the current drive on
   Windows ([0010](../docs/decisions/0010-paths.md)); creating the system
   AssetManager first makes `Resources.getSystem()` and every app
   AssetManager use this one.
5. Parses the APK as PackageManagerService does at install
   (`com.gesher.server.ApkPackage`): framework.jar's `PackageParser2`
   (`ParsingPackageUtils`: the whole manifest, with services, receivers,
   providers, permissions, meta-data and intent filters), then
   `PackageInfoCommonUtils.generate` for the `PackageInfo`,
   `ApplicationInfo` and `ActivityInfo`s, plus what installing adds (source
   and data paths, uid, `FLAG_INSTALLED`). The launcher Activity is the first
   with a MAIN/LAUNCHER intent filter. Certificates are not collected.
   It prints `gesher-app: <package> parsed by PackageParser2: N activities, ...`.
   The APK's native libraries, `lib/x86_64/*.so`, are copied into
   `ApplicationInfo.nativeLibraryDir` (`<data-dir>/lib`, `NativeLibs`), the
   app class loader's library path, as the package manager does for
   `extractNativeLibs`; dalvikvm loads them with Gesher's ELF loader
   ([native-libs.md](../docs/native-libs.md)).
6. Serves the stand-in services (below) in this process, through
   `ServiceManager.initServiceCache`.
7. Posts the launch to the main Looper and runs `Looper.loop()`. The main
   Looper may not quit, so the launch ends by posting a message that throws
   out of `Looper.loop()`: the process exits once the messages it left behind
   have run, as with `quitSafely()`. Any exception, in the launch or in those
   messages, exits with code 1.

`android.app.GesherAppDriver.launch` is a scaled-down
`ActivityThread.handleBindApplication` and `performLaunchActivity`, as
`RavenwoodAppDriver`'s constructor and `createResumedActivity` are:

- **Process:** `new ActivityThread()`, made current
  (`sCurrentActivityThread`) with a `ConfigurationController`, as `attach()`
  does; `VMRuntime.setTargetSdkVersion`; an `AppBindData`
  (`mBoundApplication`), so `currentPackageName()` and friends answer; the
  configuration from `DeviceProfile` applied to the `ConfigurationController`
  and `ResourcesManager`; the default `LocaleList`.
- **Package:** a `LoadedApk` for the APK. Its class loader is a
  `PathClassLoader` over the APK whose parent is the boot class loader, set
  into the LoadedApk directly: LoadedApk's own path (`ApplicationLoaders`,
  `ClassLoaderFactory`) also creates a linker namespace for the app's native
  libraries with the native `createClassloaderNamespace`, which Gesher does
  not register yet. The LoadedApk is put in `mPackages`.
- **Application:** a plain `Instrumentation` (`basicInit`), then
  `LoadedApk.makeApplicationInner` (the app's `ContextImpl` and its
  `Application` class from the manifest) and
  `Instrumentation.callApplicationOnCreate`.
- **Activity:** an Intent for `ACTION_MAIN`/`CATEGORY_LAUNCHER`, a `Binder`
  token, `ContextImpl.createActivityContext`, `Instrumentation.newActivity`,
  the title from the label resource, `Activity.attach` (the 20-argument form
  `performLaunchActivity` uses), `setTheme` with the activity's (or the
  application's) theme, `callActivityOnCreate`, `performStart`,
  `callActivityOnPostCreate`, `performResume`. Not `makeVisible`: no window
  is added while headless, and the decor view is never created.

It prints `gesher-app: <Activity> attach/onCreate/onStart/onResume`, and the
Application's `onCreate`, on stdout.

Not done (yet), compared with a device: no `ActivityClientRecord` in
`mActivities` (so `ActivityThread.getActivity(token)` returns null), no
`ApplicationThread` binding, no content providers, no instrumentation
package, no pause/stop/destroy, no `performTopResumedActivityChanged`.

## The stand-in services

The services are in `com.gesher.server` (`Services`, `PackageManagerService`,
`WindowManagerService`), shared by gesher-app's single-process mode and the
system server process (below), the way `RavenwoodSystemServer` serves
Ravenwood's tests. Each is a subclass of the AIDL interface's generated
`IFoo.Default` that overrides what the lifecycle calls, so javac checks every
override against the interface. `StandIn` puts a `java.lang.reflect.Proxy` in
front of it: a call to a method the stand-in does not override is logged once
on stderr (`gesher-app: stand-in IFoo.bar not implemented; returning a
default`; `system_server:` in the server) and gets `Default`'s answer (null,
0, false); with `--strict-services` (or `GESHER_APP_STRICT_SERVICES=1`) it
throws instead. The log is the list of what to implement next.

The Binder of each service is `com.gesher.server.stub.IFooStub`, a concrete
`IFoo.Stub` delegating every method to the proxy, which `app/gen/StubGen.java`
writes at build time by reflection over framework.jar's interface (a Stub is
abstract, so it cannot be a proxy itself). Its AIDL-generated `onTransact`
serves other processes; in the same process `IFoo.Stub.asInterface` returns
the stub itself, with no Parcel round trip.
An interface missing from the StubGen list in `app/build.sh` gets a plain
`Binder` that serves only its own process; `tools/check_standin_stubs.py`
(CI preflight) fails for such an interface unless it is listed there as
same-process only, with the reason.

| Name | Interface | Answers |
|---|---|---|
| `activity` | `IActivityManager` (`ActivityManagerService`) | `getContentProvider` → null (no providers: Settings and friends fall back to defaults), `checkPermission`/`checkPermissionForDevice` → granted, `getCurrentUser` → user 0; `attachApplication`/`finishAttachApplication` (below); `handleApplicationWtf` logged, the app not killed |
| `activity_task` | `IActivityTaskManager` (`ActivityTaskManagerService`) | `startActivity`, `startActivityAndWait`, `removeTask`, `getTasks` (below); `getActivityClientController` → `ActivityClientController` (the app's reports; `getDisplayId` → 0, `getTaskForActivity` → the task, 1 for the single-process driver's token) |
| `package` | `IPackageManager` | the parsed packages: `getPackageInfo`, `getApplicationInfo`, `getActivityInfo`, `resolveIntent`, `queryIntentActivities` (intent filters matched with `IntentFilter.match`), `getInstalledPackages`/`Applications`, `isPackageAvailable`, `getTargetSdkVersion`; `hasSystemFeature` → false; `getNameForUid`, `getPackagesForUid` → the packages (all share one uid) |
| `window` | `IWindowManager` | `openSession` → `StandInWindowSession` (windows added headless: ADD_OKAY, the display's frames, no surface) or what `WindowManagerService.setSessionFactory` makes; display sizes; no navigation bar; animator scales 1 |
| `display` | `IDisplayManager` | one display (`DeviceProfile`: 1080×2400, 420 dpi, the refresh rate Windows reports for the window's monitor, on); callbacks accepted and never called; sRGB, default overlay properties |
| `user` | `IUserManager` | user 0, the system user, running and unlocked |
| `input_method` | `IInputMethodManager` | `InputMethodManagerService`: one input method, Windows text input (docs/input.md "Text input") |

In single-process mode, `ServiceManager` asks `IServiceManager` for any name
not in its cache. Without a binder driver there is no servicemanager to ask,
so a stand-in
`IServiceManager` (knowing the services above, and any `addService`d later)
replaces `ServiceManager.sServiceManager`; other names get null, as on a
device for a service that does not exist.

## The system server: services in another process

`com.gesher.server.SystemServer` is system_server, lite: given APKs, it parses
them (`ApkPackage`, as PackageManagerService scans installed packages at
boot), creates the services above, registers `package`, `activity`,
`activity_task`, `window`, `display`, `user` and `input_method` with
servicemanager and serves them on four binder threads (its main thread and
three more: it calls into apps while their main threads call it). It needs binderd and servicemanager on
`$GESHER_BINDER` ([services.md](../docs/services.md)) and runs from the same
boot class path as gesher-app:

```
set GESHER_BINDER=mydev
binderd mydev & servicemanager
dalvikvm -Xbootclasspath:...:framework.jar:gesher-app.jar ... com.gesher.server.SystemServer app.apk
dalvikvm -Xbootclasspath:...:framework.jar:gesher-app.jar ... com.gesher.app.Main --system-server app.apk
```

It prints `system_server: <package> parsed by PackageParser2: ...` and
`system_server: registered package, activity, ... with servicemanager`.
`gesher-app --system-server` then waits for `package` in servicemanager, reads
the APK's package name (`ApkLiteParseUtils`) and runs as an app process the
framework's way (`android.app.GesherAppProcess`,
[0024](../docs/decisions/0024-services-app-process.md)): two binder threads,
`new ActivityThread()` and `attach(false, 0)` (→
`IActivityManager.attachApplication`), then `Looper.loop()`. A launcher thread
plays `am start -W`: `startActivityAndWait` with the MAIN/LAUNCHER intent (or
`--activity`, plus `--ez` extras). The server binds the process
(`bindApplication`, with the ApplicationSharedMemory region as a file
descriptor), and on `finishAttachApplication` sends a `ClientTransaction` of
`LaunchActivityItem` + `ResumeActivityItem`: framework.jar's own
`handleBindApplication`, `handleLaunchActivity` and `handleResumeActivity` run
(the decor view is added through the window session and laid out; nothing is
drawn). Once the activity is idle, the launcher removes its task
(`removeTask`); the server pauses, stops and destroys it with
`PauseActivityItem`, `StopActivityItem` and `DestroyActivityItem`, each after
the app reported the previous step, then tells the process to exit
(`scheduleExit`), and gesher-app prints `gesher-app: done`. An activity that
calls `finish()` goes through the same three steps. `GesherAppDriver` is not
used in this mode. Every `ServiceManager.getService` of the app goes to
servicemanager.

The rest of the app model runs through the server too
([0025](../docs/decisions/0025-services-app-components.md)): activities
starting activities (explicit or through the manifest's intent filters, the
one in front paused first, results, standard and singleTop), started and
bound services (the Binder from `onBind` reaches clients in the same process
as itself), foreground services (the notification goes to a stand-in
`notification` service), registered and manifest broadcast receivers, the
app's own content providers (installed at `bindApplication`) and a stand-in
`settings` provider for `Settings.System/Secure/Global`.
`tests/apps/components` exercises them (`--keep-task`).

Headless stand-ins on this path, until the graphics track's: the graphics and
view natives the window code reaches (`compat/framework/attach_standins.cc`),
the window session, frames timed by messages
(`debug.choreographer.vsync=false`: no vsync source), no hardware renderer
(the window session gives no surface; `GESHER_APP_HWUI=1` keeps it), and an
empty `sans-serif` typeface when there is no `/system/etc/fonts.xml`
(`handleBindApplication` needs a default family; text cannot be measured with
it, so a test app's theme has no action bar). The app process sets the
runtime's target SDK from the app's, as the zygote does. `GESHER_APP_TRACE_LOOPER=1` prints each message the
app's main Looper dispatches.

On Windows, `gesher-app my.apk --system-server` (`tools/package/gesher-app.ps1`)
starts binderd and servicemanager for a binder device of its own and the
system server with the APK, runs the app, and stops the three when it exits
(their logs: `%LOCALAPPDATA%\Gesher\logs\run-*`). `gesher-app my.apk
--single-process` runs the single-process mode. Without either, gesher-app
runs the app on the Gesher device (below).

## The Gesher device: a persistent system server

`com.gesher.app.Launcher` ([0026](../docs/decisions/0026-services-persistent-device.md))
is what `gesher-app` runs by default:

```
dalvikvm -Xbootclasspath:...:framework.jar:gesher-app.jar ... com.gesher.app.Launcher COMMAND
  launch APK|PACKAGE [--activity CLASS] [--ez KEY true|false]...
         [--window | --hidden-window | --headless [--keep-task]]
  install APK | uninstall PACKAGE | view PACKAGE URL | list | status | start | shutdown
```

The first command starts the user's Gesher device, detached (no console window;
it outlives the console): binderd and servicemanager on a binder device of its
own, and `com.gesher.server.SystemServer --persistent`. Later commands find it
(`$ANDROID_DATA/system/gesher-device`, under a named mutex) and use it; one
whose system server is gone is cleaned up and replaced. It stops on
`shutdown` or after `$GESHER_IDLE_TIMEOUT` seconds (default 600) with no app
in use; the system server keeps binderd, servicemanager and the app processes
in a job that ends them with it. An app is in use while it has an activity
(also a stopped one) or runs a foreground service (a navigation or music app).
A process whose activities are gone is cached, as on Android: it stays for a
fast relaunch but does not hold the device, also when it runs a started
background service or is bound by the system; GMS's background processes do not hold it.
A process being started (for a job, an alarm or a broadcast) delays the
shutdown until it has attached but does not restart the idle clock. Alarms
and jobs due within the timeout keep an idle device for at most one more
timeout; after that only work due now or in flight does, so an app that
reschedules itself every few seconds (telemetry) cannot keep it forever.
Alarm delivery holds are bounded to five minutes and end on completion or
listener death. Queued or active manifest/acknowledged broadcasts retain their
existing bounded delivery holds; these deliveries do not restart the idle clock.

- `install` copies the APK into `$ANDROID_DATA/app/<package>-<n>/base.apk`
  (`lib/x86_64` extracted next to it), lists it in
  `$ANDROID_DATA/system/packages.list` and adds it to the running package
  manager; the system server loads the list at start (`com.gesher.server.Installer`).
  The same APK again changes nothing; another one updates the package (its
  processes stopped first). `uninstall` removes code, data and entry. `list` asks
  the package manager (`getInstalledPackages`, `getPackageInfo`).
  Installed APK sets are parsed as a cluster: feature activities, services and
  providers, manifest split names, resource paths and isolated class-loader
  dependencies survive installation and registry reload. Split package names,
  full version codes, signatures and dependencies are checked before replacing
  a working package. See [split package contracts](../docs/research/package-split-contracts-2026-11-08.md).
  A bundle (a ZIP of APKs, recognized by content) installs the APKs described in
  [docs/installer.md](../docs/installer.md) and
  [ADR 0091](../docs/decisions/0091-apk-bundle-selection.md): a bundletool APK
  set's `toc.pb` or an XAPK's `manifest.json` names them.
- `launch` installs or updates the APK, then plays the launcher: `startActivityAndWait`
  with the MAIN/LAUNCHER intent from no app process. The system server starts the
  package's process: a dalvikvm with its own runtime options running
  `android.app.GesherAppProcess --package P --start-seq N --target-sdk S`
  (`com.gesher.server.Zygote`), whose output goes to `logs/<package>.log`; it attaches
  with its start sequence number and is driven as above. The launcher copies the log
  to the console and waits until the package's process is gone, then exits with its
  exit code (`gesher-app: done` when it is 0). By default the app's windows are Win32
  windows its own process creates and draws (`--window`; `--hidden-window`: off the
  desktop; [0029](../docs/decisions/0029-graphics-app-windows.md)): the app runs until
  they are closed, which finishes the activity. `--headless` (or
  `GESHER_APP_WINDOW=headless`): no windows, and the launcher removes the task once the
  activity is idle (unless `--keep-task`).
- The system server starts a package's process whenever something needs it: an
  activity (also from another app, through an implicit intent), a service, a manifest
  receiver, a content provider (`getContentProvider` waits until the new process
  publishes it). A process exits when it has no activity, service or client of its
  providers left. `tests/apps/peer` and components' `CrossActivity` exercise it across
  two packages.
- The control calls without a framework API (install, uninstall, status, shutdown, a
  package's last exit code) go to the system server's `gesher` service
  (`com.gesher.server.GesherService`).
- `launch PACKAGE` starts an installed package without its APK. After `install` (and
  `launch APK`'s install step) the launcher makes the package's Start menu shortcut,
  `Gesher Apps\<label>.lnk` running `gesher-app launch PACKAGE`, with the app's icon
  drawn by the framework into a `.ico` and the AppUserModelID `Gesher.App.<package>`
  that the system server also gives the package's processes
  (`GESHER_APP_USER_MODEL_ID`; `GesherAppProcess` sets it); `uninstall` removes it
  (`com.gesher.app.shell`, [docs/installer.md](../docs/installer.md),
  [0028](../docs/decisions/0028-shell-start-menu-apps.md)). `install APK
  --desktop-shortcut` also puts that shortcut on the user's desktop, recorded as
  `desktop_link` (never in portable Gesher or with `GESHER_SHORTCUTS=0`); `uninstall`
  removes the recorded link.
- `apk-info APK OUT` reads an APK or bundle without installing it or starting the
  device and writes `OUT` (UTF-8 `key=value` lines: `package`, `version_code`,
  `version_name`, `label`, `icon`, and `installed_version_code`,
  `installed_version_name`, `desktop_shortcut=1` when they apply). gesher-launch runs it
  for an APK opened from Explorer, then asks the user before it runs `install` (the
  same version installed: `launch PACKAGE` directly), and launches the app only when
  the user clicks Open ([docs/installer.md](../docs/installer.md#opening-an-apk-from-explorer)).
  `gesher-app my.apk` itself still installs and runs without asking.
- The custom schemes of a package's BROWSABLE VIEW filters (an OAuth redirect's) become
  per-user URL protocols at `install`, running `gesher-launch view PACKAGE "%1"`;
  `uninstall` removes them. `view PACKAGE URL` starts ACTION_VIEW of the URL in the
  package, in its task when it runs (`ActivityOptions.setLaunchTaskId`), so the
  activity that waits for the redirect gets it (AppAuth's RedirectUriReceiverActivity
  hands it down with `FLAG_ACTIVITY_CLEAR_TOP | FLAG_ACTIVITY_SINGLE_TOP`, which the
  system server delivers to the activity below with `onNewIntent`).
- Apps that look for a browser before they open a page (AppAuth's `BrowserSelector`)
  find `com.gesher.browser`, a synthetic package like the GMS ones
  (`com.gesher.server.BrowserPackageSupport`: a full browser's VIEW http/https
  BROWSABLE filter, a signature, no custom tabs service). Starting it, as any http(s)
  or mailto VIEW nothing else handles, opens the URL with Windows' default handler
  (`WindowsHost.openUrl`).

## Classes framework.jar does not have

`SystemServiceRegistry`'s static initializer calls each mainline module's
`*FrameworkInitializer.registerServiceWrappers()` (or `initialize()`) and
names a few classes from outside framework.jar as class literals.
framework.jar is compiled against those modules' API stubs
([framework-build.md](../docs/framework-build.md)) and does not contain them,
so without them the initializer, and with it every `getSystemService`, would
fail. `app/compat-java` has a no-op initializer for each module not in
framework.jar (Connectivity, Wi-Fi, Bluetooth, NFC, AppSearch, Health,
Stats, Media, Scheduling, SDK sandbox, AdServices, UWB, Safety Center,
Nearby, OnDevicePersonalization, OnDeviceIntelligence, DeviceLock,
Virtualization, ConfigInfrastructure, EnhancedConfirmation, Profiling,
Ranging, and the telephony module's `TelephonyServicesInitializer`) and
empty placeholders for `LocationManager`, `CountryDetector` and
`TetheringManager`. Those services are simply not registered. The framework's
app-process path reaches a few more module classes; `app/java` has
placeholders for them (they need framework types): `android.net.TrafficStats`
(`handleBindApplication` calls `init`; no traffic accounting),
`android.app.role.RoleManager` and `OnRoleHoldersChangedListener` (registered
as `role` by `RoleFrameworkInitializer`: no roles are available or held, and
`createRequestRoleIntent` returns the request-role `Intent`, which the activity
manager answers as Android's role controller answers a request for an
unavailable role: no UI, `START_SUCCESS`, and `RESULT_CANCELED` to an activity
that started it for a result (an intent naming a package or component still
does not resolve); privileged APIs
enforce their Context permissions and cross-user admission, result-bearing
mutations report failure, and unsupported void mutations throw
`UnsupportedOperationException` without creating role state. The profile-group
active-user APIs instead throw `IllegalStateException` after client argument
validation and before permission checks, following the unavailable-capability
path in [Android 16 RoleService](https://android.googlesource.com/platform/packages/modules/Permission/+/refs/tags/android-16.0.0_r4/service/java/com/android/role/RoleService.java).
Gesher has no role controller or profile-group role state),
`android.app.sdksandbox.sandboxactivity.SdkSandboxActivityAuthority` and
`ActivityContextInfo` (no intent starts an SDK sandbox activity),
`android.app.sdksandbox.SdkSandboxManager` (only the static capability query:
disabled, with no named/typed service or SDK execution APIs),
`android.app.usage.NetworkStatsManager` and its result types (a named/typed
wrapper whose summary queries report unavailable accounting through the
documented `RemoteException`; no host traffic or zero-usage samples),
`android.util.StatsEvent`/`StatsLog` (no statsd: events are dropped), and
`android.health.connect.HealthConnectManager` (`AppOpsManager.permissionToOp` asks it
whether a permission is a health permission: none is). Apps reach one more:
`android.net.nsd.NsdManager` and `NsdServiceInfo` (the Connectivity module's network
service discovery, `servicediscovery`, registered by `ConnectivityFrameworkInitializer`).
It runs on Windows' DNS-SD: discovery through `DnsStartMulticastQuery`; resolution
and `registerServiceInfoCallback` from real mDNS answers to QU questions, received unicast on an ephemeral port (TXT kept
byte-exact); registration through Windows' own responder (`DnsServiceRegister`,
which probes, renames on a conflict and withdraws the service when the process
ends). A registration Windows cannot publish exactly (subtypes, a custom host or
TTL, TXT values that are empty, not UTF-8 or contain NUL, a name with a dot)
fails with `FAILURE_INTERNAL_ERROR`; see
[docs/research/nsd-windows-resolve-register-2026-11-28.md](../docs/research/nsd-windows-resolve-register-2026-11-28.md). When
framework.jar (or a module jar ahead of gesher-app.jar on the boot class path)
brings the real class, it wins.

One placeholder has behaviour: `android.provider.DeviceConfig`, through which
framework.jar reads its server-side flags (autofill reads them on resume). It
keeps flags in the process: nothing sets one, so each read answers the
caller's default; `setProperty` sets one and tells the namespace's listeners.
Another reads: `android.os.flagging.AconfigPackage` (and
`AconfigStorageReadException`), the ConfigInfrastructure module's reader of
aconfig flag storage, through which the framework's manifest parser
(`AconfigFlags`) evaluates `android:featureFlag` (framework-res.apk's manifest
has many; parsing it died on a NoClassDefFoundError). Gesher has no flag
storage: the values are those its framework was built with, so `load` finds a
package by its generated `<package>.Flags` class on the boot class path and
answers its accessors; a package Gesher lacks is `ERROR_PACKAGE_NOT_FOUND`, an
undeclared flag the caller's default, as on a device.

## Building

```
app/build.sh <out> --framework-classes <framework classes dir|jar> [--core-classes <libcore java.base dir>]
tests/apps/lifecycle/build.sh <out> --framework-res <framework-res.apk> \
  --framework-classes <dir|jar> [--core-classes <dir>]
```

`app/build.sh` generates the service stubs (`app/gen/StubGen.java`, run on the
JDK with framework.jar's classes on the class path) and writes
`gesher-app.jar` (one `classes.dex`) and `build.prop`;
the test app's script writes `lifecycle.apk` (aapt2 against
framework-res.apk, javac, d8, zipalign; unsigned, as gesher-app does not
verify signatures). Both download d8 9.5.26 (or use `R8_JAR`); the test app's
also downloads build-tools r36.1 for aapt2 and zipalign (or uses
`BUILD_TOOLS_DIR`).

## The test app

`tests/apps/lifecycle` is one launcher Activity, `LifecycleActivity`, and an
`Application` class, both named in the manifest. Each callback prints a line;
on resume the Activity prints its title (from `@string/activity_label`), a
string resource, an attribute set by its own theme (`gesherMarker`) and one
inherited from the theme's framework parent
(`Theme.Material.Light.NoActionBar`'s `windowActionBar`):

```
LifecycleApplication onCreate, package=com.gesher.lifecycle, app_name=Gesher Lifecycle
gesher-app: com.gesher.lifecycle.LifecycleApplication onCreate
gesher-app: com.gesher.lifecycle.LifecycleActivity attach
LifecycleActivity onCreate, savedInstanceState=null
gesher-app: com.gesher.lifecycle.LifecycleActivity onCreate
LifecycleActivity onStart
gesher-app: com.gesher.lifecycle.LifecycleActivity onStart
LifecycleActivity onPostCreate
LifecycleActivity onResume, label=Lifecycle Activity, greeting=Hello from a resource, theme attr=from-theme, windowActionBar=false
gesher-app: com.gesher.lifecycle.LifecycleActivity onResume
gesher-app: done
```
