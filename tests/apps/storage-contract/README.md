# App storage and dynamic DEX across process restart

This signed test APK runs the same public Android operations on Android 16 and
Gesher. It opens an app's default credential-encrypted context and an explicit
device-protected context after user unlock. Both use the same file, preference
and SQLite database names. The test checks separation immediately after writes
and persistence when a different process opens the same app data.

Each process also loads a fixture-only class from a separately compiled DEX
archive and from memory through the public
[DexClassLoader](https://developer.android.com/reference/dalvik/system/DexClassLoader)
and [InMemoryDexClassLoader](https://developer.android.com/reference/dalvik/system/InMemoryDexClassLoader)
APIs. The fixture checks parent isolation, class identity, independent static
state, explicit direct-buffer bounds and rejection of a malformed DEX. The
archive is made read-only before its data is written to follow the
[Android 14+ dynamic-code rule](https://developer.android.com/about/versions/14/behavior-changes-14#safer-dynamic-code-loading).

The Android contract is documented by
[Direct Boot](https://developer.android.com/privacy-and-security/direct-boot)
and [Context.createDeviceProtectedStorageContext](https://developer.android.com/reference/android/content/Context#createDeviceProtectedStorageContext()).
An independent writable copy exercises the target SDK boundary of the same
rule. Android 16 is expected to execute the owned fixture archive at target 33
and reject it with `SecurityException` at target 36. The same signed variant
must be used on both platforms for each comparison.

This fixture covers F48, F50, K09 and T02 in [issue #56](https://github.com/gesher-runtime/gesher/issues/56).
A locked-user boot, user unlock transition, migration and multi-user storage
require separate cases.

## Build

Run from this directory with JDK 17+, Python 3, Android SDK Platform 36 and
Build Tools 36.0.0.

```sh
mkdir -p out
./build.sh "$ANDROID_SDK_ROOT" out/storage.apk out/test.p12 36
./build.sh "$ANDROID_SDK_ROOT" out/storage-target33.apk out/test.p12 33
python3 -m unittest -v
```

Use the same signed APK on the two platforms. Record the printed signer
SHA-256, the APK SHA-256 from each platform's staged file and the Android
fingerprint, SDK and ABI. Record the Windows host architecture and the
Gesher release or source revision plus runtime component hashes. Keep the
fixture key and transient captures outside version control.

## Android 16 reference

Run on a disposable emulator or a dedicated test device that contains no
installation of this fixture. Select the device explicitly with `ANDROID_SERIAL`
when more than one is connected. Use a clean install, unlock the user, and wait
for the tagged seed record before force-stopping the package and relaunching.
Capture the two tagged records from logcat using the `tag` output format.

```sh
adb shell getprop ro.build.fingerprint
adb shell getprop ro.build.version.sdk
adb shell getprop ro.product.cpu.abilist
adb push out/storage.apk /data/local/tmp/gesher-storage-contract.apk
adb shell sha256sum /data/local/tmp/gesher-storage-contract.apk
adb shell pm install /data/local/tmp/gesher-storage-contract.apk
adb logcat -T 1 -v tag 'GesherStorageContract:I' '*:S' >out/android.log &
logcat_pid=$!
adb shell am start -W -n org.gesher.contracts.storage/.StorageActivity
# Wait for the tagged seed row to appear in out/android.log.
adb shell am force-stop org.gesher.contracts.storage
adb shell am start -W -n org.gesher.contracts.storage/.StorageActivity
# Wait for the tagged restart row to appear in out/android.log.
kill "$logcat_pid"
```

## Windows / Gesher

Use an empty, dedicated Gesher test profile and a local APK path on the same
drive as the runtime. Use the managed launcher twice with the same profile.
Shut down only that isolated test device between launches so the second result
must come from a new app process. Save only lines starting with
`GesherStorageContract ` from launcher/app stdout for both launches, in sequence.
Look at the profile's app log if startup fails or the launcher omits stdout.
Use the normal launcher and no injected test service. Do not reuse an existing
user profile. The `GESHER_PROFILE` override is available in builds supporting
the portable profile work.

```powershell
$env:GESHER_PROFILE = 'C:\test\storage-new-profile'
Get-FileHash C:\test\storage.apk -Algorithm SHA256
gesher-app install C:\test\storage.apk
gesher-app launch org.gesher.contracts.storage --headless --keep-task
gesher-app shutdown
gesher-app launch org.gesher.contracts.storage --headless --keep-task
gesher-app shutdown
```

Compare independent captures with the matching lower-case APK digests.

```sh
python3 compare.py --android out/android.log --windows out/windows.log \
    --android-apk-sha256 "$ANDROID_APK_SHA256" --windows-apk-sha256 "$WINDOWS_APK_SHA256"
```

Repeat from a clean install and a fresh profile for the target 33 variant,
passing `--target-sdk 33` and its own APK digests to the comparator.

The comparator requires every storage and class-loader check in both phases and verifies that the
startup IDs differ while the storage token persists within each platform.
Retain an unsuccessful startup, blocked result or missing phase as a test
failure to complete. Keep launch-only evidence outside the functional result.

## Recorded comparison

Both platforms executed the same separately signed APK for each target. The
reference was the Android 16 ARM64 system image, API 36 and fingerprint
`Android/sdk_phone64_arm64/emu64a:16/BE2A.250530.026.D1/13818094:userdebug/test-keys`.
Windows was Windows 11 Pro 26H2 ARM64 (build 26300.10075) under Parallels. Gesher's x64 Windows
runtime ran through Windows emulation, in an isolated portable profile with the
managed launcher. The runtime is 0.2.0.3123 from [package run 45668397258](https://github.com/gesher-runtime/gesher/actions/runs/45668397258)
at [156abd94](https://github.com/gesher-runtime/gesher/commit/156abd94bbe733e07171931027d5eb3613565dc1).
Its portable ZIP SHA-256 was
`3efa411cd6538ebca1cbe477a8f97ea8ca31ba1f66676c13906c83fb15fe6c15`.
The shipped `dalvikvm.exe` SHA-256 was
`f8db9f613eb58312998fe9cdfea9b59813e97a0b89906c82da4aa0a5b7c88f35`.

| Target SDK | APK SHA-256 confirmed on both guests | Paired observations |
| --- | --- | --- |
| 33 | `b6ff4bc3039537c54bd39d51a9682b32bad18bb0605bb8f17ba89ae61d8c7289` | 34/34 passed. Both ran the writable test archive. |
| 36 | `763602fdf1c993646be1a05bf127c80e837e4beaf8c6840eebf63127f93c8f01` | 32/34 passed. Android rejected the writable test archive at startup and after restart. Gesher loaded its class both times. |

Both APKs used the test certificate SHA-256
`136b5f0535eec269566e79a2a0bf0bba916258d0bc18ab7dcebf9d6175ea9953`.
The 32 matching checks in each profile cover separate CE/DE data and dynamic
DEX behavior under read-only file and memory loaders. The Windows failure is
scoped to the retained runtime. No exact current-main Windows build or
standalone-Gesher process was run. The Android ART check for read-only DEX is
compiled behind Android target handling. Windows needs equivalent admission
for app-written DEX while ordinary installation and launch continue to use
authorized base and split APKs.

### Windows compatibility fix

Windows ART now checks the writable-file contract at file-backed DEX admission.
The default target boundary is Android 14, matching the pinned
[libcore change](https://android.googlesource.com/platform/libcore/+/refs/tags/android-16.0.0_r4/dalvik/src/main/java/dalvik/system/DexFile.java#66).
Managed installs publish read-only base and split APKs and record a SHA-256 of each
at install, in `data/system/packages.list`. At every boot, each installed package whose
APKs are writable (code an older release left writable, or a file whose read-only
attribute was lost to a restore or a sync tool) is checked against that record and made
read-only again; nothing is hashed when every APK is already read-only. Code from older
releases has no record, so the code that just parsed and passed admission becomes its
baseline. A package whose files differ from the record (including an added or removed
split) is reported as corrupted, is not loaded and is not marked read-only. A package
whose files cannot be read at that moment is kept and checked at the next boot. An
unchanged reinstall of the same APK restores the attribute and records a current digest.
Standalone launch uses a source that is already read-only in place, with its own path.
A writable source is never modified: its bytes are published atomically and read-only
as `data/standalone-code/<SHA-256>.apk`, the digest being computed while copying, and
that copy is reused by later launches of the same content after its content is hashed
again. Every launch that stages a writable source removes the copies no live process
leases (a shared lock held for the life of the launching process).

The runtime's own code is Gesher's read-only system image, as `/apex` and `/system`
are on Android, so apps reopen it as they do there (issue 769: Aurora Store's
HiddenApiBypass builds `new PathClassLoader(System.getProperty("java.boot.class.path"), null)`
at startup). The boot class path jars stay ordinary files in the installation
directory: `patches/art/0812` exempts from the rule a DEX path whose `realpath()`
(the final Windows path of the open file, so `..`, links, junctions, 8.3 names and
letter case cannot make another file match) equals the `realpath()` of an entry of the
running VM's boot class path. Whoever can write those files already controls every
process's boot code, so the exemption adds no injection path. Nothing else is exempt:
a writable copy of a boot jar in app storage is refused like any other app file, and
the installation directory's other files are not covered. The shared libraries apps
name in `<uses-library>` (`org.apache.http.legacy` and the others) load from the
profile's `system/framework` copies, not from the installation directory: both
launchers (`gesher-app.ps1` and `gesher-app.exe`) publish those copies read-only and
make a writable copy read-only again at the next launch.

What the read-only state and the digests guarantee: the read-only state is the Windows
attribute, checked when a file is opened. It stops ART and other programs that honour it
from writing the file. It is not a security boundary: any process of the Windows user,
including the apps Gesher runs, can clear the attribute and rewrite installed code, the
recorded digests in `packages.list` and the content-named copies. The digests detect
accidental damage to installed code, not tampering.

Evidence that predates the integration change: everything in this section from the
34-check runs down to the retained-build notes was measured with the build whose
standalone launch copied the source to a new, randomly named file on every launch and
removed it on normal exit (`launch-*.apk`). The content-addressed reuse, the per-boot
repair with digest verification and the sweep described above are covered by the
Windows CI tracks `91-dynamic-code.ps1` (real ART at target 33, 34 and 36, and
`ApkCode`, including a second process refusing an exclusive lock on a leased copy) and
`61-aot2.ps1` (writable and read-only standalone sources), and by the split-package
contract's repair, adoption and corrupted-digest cases, not by those hand runs.

The same target 33 and 36 APKs listed above passed all 34 checks each in both
managed and standalone Windows launches. Each run used two distinct app
processes and retained its own CE/DE contents. The target 33 APK loaded the
writable control archive, and the target 36 APK received `SecurityException`
on both starts. Read-only file loads and in-memory loads succeeded in both
profiles. Before the second managed launch the test cleared the read-only
attribute on the installed base. Startup restored it (every boot does, for any
installed package that has a writable APK) and loaded the original code. The standalone launches preserved the writable source and its SHA-256.

The focused split-package contract also passed 630 checks on Windows ART,
including writable-to-read-only repair of the base and both splits and
loading the feature's actual classes afterward. The retained original build
failed at the first installed base write-access assertion.

The local Windows ART executable for this comparison was built at integrated
source `df594e2062cef5b1a13b81aba5704850ba04c656` with SHA-256
`5d78707e5dae217e04dc4cc54587a01cc3757cb35c08138d4195b6cdbc9c2122`.
The candidate app Java donor SHA-256 was
`479eb47321e67cac2125b85ecdea65a9cecb4e3a54ad8d24d7df54c6a17b6c49`.
The remaining boot assets came from `156abd94`. In this donor run, APK execution
fell back from the retained dex2oat build. Packaged AOT, third-party shared
libraries and abrupt standalone process termination remain unverified.
