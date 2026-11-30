# 0098 — The ART symbol layer: libart.so for ART-hooking frameworks

**Status:** accepted, 2026-11-29 (native-libraries track; maintainer decisions
of 2026-11-29 on issue #695)

Extends [0086](0086-packer-art-hooks.md), whose x86-64 stand-in libart.so it
replaces. Code: `compat/bionic/art_shim.cc` (the image and its loading),
`compat/bionic/art_symbol_layer.cc` (the host functions and ART's
dispatchers), `compat/art/art_symbol_layer.cc` (ART's side),
`patches/art/0805-art-symbol-layer-hooks.patch`, `compat/bionic/jni_bridge.cc`
(activation), `compat/elf/fs_rewrite.cc` (the write watch),
`compat/posix/src/procfs.cc` and `mman.cc` (maps fidelity).

## Context

LSPatch embeds Xposed modules into an APK (issue #695: a SmartThings build that
carries the uTag module). Its native library, `liblspatch.so`, uses LSPlant,
which LSPosed, Pine-based and other frameworks also use, and Dobby as its
inline hooker. On a device it works on ART's own code, by symbol:

- **It finds libart.so in `/proc/self/maps`** (LSPosed's `ElfImg`): among the
  lines naming `libart.so`, parsed with `sscanf("%llx-%*x %4s %*x %*s %*d
  %255s")`, the first `r--p` line followed by `r-xp`, else the first `r-xp`,
  else the first `r--p` (the `p` is required). It opens that path, reads the
  file's section headers (`.dynsym`, `.dynstr`, and the bias as `sh_addr -
  sh_offset` of the first `SHT_PROGBITS` after them), `.symtab` and
  `.gnu_debugdata`, and resolves a name through `DT_GNU_HASH`, `DT_HASH`, then
  `.symtab` (`STT_FUNC`/`STT_OBJECT` with a size), as base + `st_value` - bias.
  It never calls `dlopen` or `dlsym` for libart.so.
- **It calls** `GetMethodShorty`, `Thread::CurrentFromGdb`,
  `mirror::Class::GetDescriptor(std::string*)` and `GetClassDef`,
  `Runtime::SetRuntimeDebugState` (also on a zeroed 4 KiB buffer of its own, to
  find the field's offset), `ScopedSuspendAll` and
  `gc::ScopedGCCriticalSection` (constructed in its own storage),
  `JitCodeCache::MoveObsoleteMethod`, `DexFile_setTrusted` and `PrettyMethod`;
  it reads `Runtime::instance_` and uses `art_quick_to_interpreter_bridge` as
  an entry point.
- **It hooks** `mirror::Class::SetStatus`, `ClassLinker::RegisterNative`,
  `UnregisterNative` and `FixupStaticTrampolines`, `JitCodeCache::DoCollection`
  (and LSPatch `ProfileSaver::ProcessProfilingInfo`): Dobby writes a 6-byte
  `jmp [rip+disp32]` over the function's first instructions, its 8-byte target
  in memory it maps with `MAP_FIXED` into the first gap of `/proc/self/maps`
  within 2 GiB, and relocates the displaced instructions to a trampoline (the
  "backup" the hook calls).
- Everything else is managed: LSPlant reads and writes `ArtMethod` fields at
  offsets it measures at run time, and installs its own trampolines as entry
  points. Gesher's ART uses the device's managed ABI (ADR 0006), so that part
  needs nothing.

Gesher's ART is AOSP's, built as Windows code inside `dalvikvm.exe`: there is
no ELF `libart.so`; its functions use the Microsoft x64 calling convention,
while loaded code calls with System V's; and patching a function's PE code
would hand Microsoft-ABI arguments to System V code. ADR 0086's stand-in
exported only `LoadClass` and was loaded only for Ijiami's shell names.
`/proc/self/maps` showed a read-only private file view as `s` (`r-xs`), and
`ElfImg` then finds no base.

## Decision

### `/proc/<pid>/maps` shows private file mappings as `p`, for every app

A `MAP_PRIVATE` file view that is not writable is mapped read-only (its
protection alone cannot tell private from shared); `procfs.cc` now asks
`mman.cc`'s registry (`MappedViewPrivate`) and shows it as `p`, as Linux
does. A view that was copy-on-write from the start (its section or first
protection), now also an executable one, is `p` as before; anything else
(shared views, views gesher-base did not make) stays `s`. This is a fidelity
fix for every app, not specific to this layer.

### A stand-in libart.so in every process that loads x86-64 code

The JNI bridge loads the layer (`EnsureArtSymbolLayer`) before the first
x86-64 library an app loads runs any code (also for a path it cannot read the
ELF header of, such as an `apk!/` entry). It is present from then on, as
libart.so is in every process on a device. `GESHER_ART_SHIM=0` turns it off.

**Why not detect frameworks.** ADR 0086 gated its stand-in on shell names
because that stand-in came with process-wide changes (a caller-ABI JNIEnv
table that turns ART's core platform API enforcement off), it had one known
consumer, and a name was the only signal. A hooking framework gives no such
signal before it acts: it is embedded under any library name (LSPatch's
`liblspatch.so`, Pine's, SandHook's, an app's own), it resolves libart.so from
`/proc/self/maps` before it does anything Gesher could observe, and by then a
missing libart.so has already made it give up. Detecting code patterns or
library names would miss most frameworks and would be a heuristic; presence
is what a device does. What remains gated:

- the caller-ABI JNIEnv table and the `LoadClass` call into the stand-in stay
  limited to ADR 0086's packers (their names), unchanged;
- **ART's hooks** (below) stay off — null pointers, one atomic load per call
  — until loaded code makes the stand-in's code writable, which is what every
  inline hooker must do to patch it. That is the generic, behaviour-based
  activation for any ART-hooking framework.

**Cost for an app that does not hook.** Once per dalvikvm build, a 12 KiB file
under `$ANDROID_DATA/system/gesher-art/x86_64-<hash>/libart.so` (older ones
pruned after a day, as in ADR 0086); per process, an address reservation, an
ELF load of three pages (about a millisecond) and three `/proc/self/maps`
lines; one atomic load in each of six ART functions. A Java-only app gets
nothing; so does one whose libraries are all arm64 and read from files the
bridge can check (an `apk!/` entry, whose ELF header it does not read before
loading, gets the layer whatever its machine).

**What apps can see.** A `libart.so` in `/proc/self/maps`,
`dl_iterate_phdr` and `dlopen("libart.so")`, as on a device. It names itself
as Gesher's by its directory and holds no ART code; its symbols are the
device's names, each doing what ART's function of that name does on Gesher's
real ART (below). The functions frameworks hook only on a Java-debuggable
runtime (`Instrumentation::*MethodsCode*`, `JniIdManager::EncodeGenericId`)
are not provided; neither are `ClassLinker::SetEntryPointsToInterpreter` and
the local `GetOptimizedCodeFor`, which Android 16's libart.so does not have.

### The image (table-driven)

`kArtLayerSymbols` lists every symbol: its device name (LP64 mangling: `m`/`l`
where Windows' LLP64 has `y`/`x`), its kind and whether a device has it only in
`.symtab` (`GetMethodShorty`, `DexFile_setTrusted` and
`art_quick_to_interpreter_bridge` are static there). Each function is 32 bytes
of System V code: `push rbp; mov rbp, rsp; pop rbp` and eleven one-byte NOPs,
16 bytes of whole, position-independent instructions any inline hooker can
displace (5-, 6-, 12- or 14-byte jumps), then `jmp [rip+GOT]`. Not multi-byte
NOPs: Dobby's x86 decoder takes `0F 1F` for two bytes without its ModRM, and
the first trial (SmartThings) crashed in the backup it built from one. The GOT slots are bound with
`R_X86_64_GLOB_DAT` against hidden imports (`__gesher_art_layer_NN`) that only
the loading thread resolves (`ResolveArtShimImport`, as in ADR 0086), then made
read-only (as RELRO is on a device): loaded code cannot redirect them, and the
only host-reachable code it can patch is these prologues, which exist to be
patched. `LoadClass` keeps ADR 0086's body. The section headers put `.dynsym`
and `.dynstr` before `.text`, as `ElfImg`'s bias rule needs.

The file is in a directory every app shares
(`$ANDROID_DATA/system/gesher-art`), named after its contents and reused
when its bytes match. After loading it, the layer compares the mapped
read-execute segment with the image it built and the GOT with its targets, and
fails for good if either differs (another process could replace the file
between the comparison and the mapping); the prologue bytes the dispatchers
compare against are the image's, never read back from memory. Under per-app
AppContainer isolation ([0090](0090-appcontainer-app-isolation.md)) this
directory must be read-only to app processes, so that no app can place code
there for another to load; the image then has to be written outside the app
processes (today each process writes it, which isolation does not yet
cover). The comparison covers the moment of the check only: a private view
(`FILE_MAP_COPY`) still shows later in-place writes to the file in pages the
process never wrote, so until that directory is read-only to app processes,
a process with write access to it could still change the code afterwards. A
check that fails after the object loaded is final for the process: the ELF
loader cannot unload it, and a retry would map a second libart.so. That
libart.so stays visible in `/proc/self/maps` and `dl_iterate_phdr`, but it is
never published or armed: hooks placed on it have no effect.

### What each function does

The GOT targets (`compat/bionic/art_symbol_layer.cc`) call ART's side
(`compat/art/art_symbol_layer.cc`):

- **JNIEnv arguments** (`GetMethodShorty`, `DexFile_setTrusted`) are mapped to
  ART's own JNIEnv by the JNI bridge (its proxy's `Real`).
  `DexFile_setTrusted` calls ART's native of `DexFile.setTrusted`, so ART's
  own check (Java-debuggable only) decides.
- **`std::string`** (`GetDescriptor`'s storage, `PrettyMethod`'s result): ART
  fills a host string; the caller's is written in libc++'s layout (the NDK's
  and the device's), a long one allocated with the shim's `malloc`, which the
  caller's `operator delete` frees; a previous long value is freed. A
  descriptor that points into the dex file is returned as is, the storage
  untouched, as on a device.
- **`ScopedSuspendAll`, `gc::ScopedGCCriticalSection`**: the caller's storage
  is laid out for its build of ART; ART's object is created on the host and
  kept by the caller's address until its destructor.
- **`Runtime::SetRuntimeDebugState`** acts on the pointer it is given, as on a
  device: on a framework's zeroed buffer it writes only the field (so LSPlant
  finds the offset it then uses on the real Runtime).
- **`Runtime::instance_`** holds the Runtime; **`art_quick_to_interpreter_bridge`**
  must be ART's bridge itself (a framework stores it as an entry point, and ART
  recognizes the bridge by address). Its `st_value` is bridge - base, so the
  image depends on where it loads: the layer reserves a base at a fixed
  distance (64 GiB) from the bridge, rounded to 64 KiB, so the file is the same
  in every process of one dalvikvm build (image ASLR moves by 64 KiB
  multiples); other candidates follow if it is taken.

### ART calls its hookable functions through the stand-in once it is patched

`patches/art/0805` adds, at the start of the six functions, a check of
`gesher_art_layer_hooks[i]` (null for every app until armed). When it is set,
the dispatcher compares the stand-in function's first 16 bytes with the
image's: unchanged, ART's body runs; changed (hooked), it sets the thread up
for loaded code (`EnterLoadedCode`, ADR 0014: these run on ART's own JIT, GC
and signal-catcher threads too) and calls the stand-in function with the
device's System V arguments (a `Handle` or `ObjPtr` by value as its one
word). The hook runs; its backup runs the displaced instructions and reaches
the GOT target, which marks this thread as calling the original of this
function and calls ART's function again: its check lets that one call through
to ART's body and clears the mark, so nested calls are hooked again. The
comparison uses two relaxed 8-byte loads: while a hooker is writing its jump,
ART may see the old or the new bytes, or both halves, and run the old code or
the partly written jump, as ART would on a device running the patched
function directly. ART's
private originals (`FixupStaticTrampolines`, `ProcessProfilingInfo`) are
called through member pointers named in an explicit instantiation.

The dispatchers are installed (armed) the first time loaded code makes memory
in the stand-in's code writable — `mprotect` with `PROT_WRITE` or `MAP_FIXED`
over it (`elf::WatchCodeWrites`) — which an inline hook must do. The watch
is installed before the layer is published to any other thread, so no hook
can come before it.

### Near memory for inline hooks

Windows reserves address space only at 64 KiB boundaries; Dobby maps its 8-byte
slot with `MAP_FIXED` at the page of max(gap start, function + 6 - 2 GiB).
The layer's functions are all in its first page and its base is 64-KiB aligned
and high in the address space, with free space below: that address is then
64-KiB aligned and free, and Dobby's later slots come from the same page.

## Consequences

- An ART-hooking framework's x86-64 code finds, calls and hooks ART as on an
  Android 16 device; ADR 0086's Ijiami path uses the same stand-in.
- **Tests (CI):** `tests/native/art_symbol_layer_test.cc` with
  `tests/native/art_lsplant_test.so` (NDK C++, our own code doing what LSPlant
  and Dobby do; track 40): maps shows `p`/`s` for private/shared file
  mappings and `r-xp` for the stand-in; every symbol resolves through
  `ElfImg`'s rules to the layer's address, the bridge to ART's; every call
  function, called from the library with distinct values in each argument,
  reaches ART's side (faked) with them, std::strings arriving in the library's
  libc++; ART's hooks stay off until the library patches the stand-in Dobby's
  way (near slot with `MAP_FIXED`), then each hookable function called as ART
  calls it runs the hook with its arguments, the backup reaches ART's original
  and ART's body runs once; an unhooked one runs ART's body; a hook runs on a
  thread that never ran loaded code, with working TLS.
  `tools/net-tcp-priority/test-selected-policy.py` reverses the exact
  `procfs.cc`/`mman.cc`/`internal.h` additions before its earlier transitions
  (the OFD qualification is unchanged).
- **ART's own side in CI:** `gesher.ArtLayerDispatchTest` (track 40, in
  `jni-test.dex`) loads `art_lsplant_test.so` into the VM, which hooks the
  stand-in's `SetStatus`, `RegisterNative` and `UnregisterNative` Dobby's way;
  ART's class initialization and JNI `RegisterNatives`/`UnregisterNatives`
  then reach the hooks with ART's arguments (the `ArtMethod` being
  registered), and the backups reach ART's bodies (the class initializes, the
  native runs, then is gone). `DoCollection`, `FixupStaticTrampolines` and
  `ProcessProfilingInfo` are not triggered deterministically there; their
  dispatch is the same code, run by the host test and in the app below.
- **Local fixtures (never committed):** LSPlant (a099019, with its
  `dex_builder` submodule at d2d5423) and Dobby (05a09ac) built from source
  (with clang 23 against NDK r28's sysroot: LSPlant needs a newer clang than
  NDK r28's) into a library that initializes LSPlant on Gesher's ART, hooks a
  static Java method, calls the original through the backup, also through
  reflection, and unhooks: all pass, with JIT and with `-Xint`.
- **On a local build (2026-11-29)**, the LSPatch 0.8 build of SmartThings
  (`com.samsung.android.oneconnect`, uTag module embedded; its
  `liblspatch.so` loaded from `base.apk!/assets/...`, which needs the `apk!/`
  loader of issue #695) runs LSPatch's bootstrap with the uTag module loaded
  (it broadcasts `SMARTTHINGS_RESUMED`) and shows SmartThings' intro screen
  (`IntroActivity`). Two problems remain, neither in this layer:
  - The **first** launch after installing stops in `System.load` of
    `liblspatch.so` with `NoClassDefFoundError: Class not found using the
    boot class loader`. ART's background verification of the in-memory dex
    LSPatch loads (`<data dir>/Anonymous-DexFile@N.jar`, as on a device)
    reaches `android.content.res.XResources` before LSPosed installs the
    class loader that defines its superclass (`xposed.dummy.XResourcesSuperClass`);
    a verification thread cannot call into Java, so ART marks the class
    erroneous with the preallocated error, and LSPatch's `LSPLoader` rethrows
    it on the main thread. LSPatch tries to disable that verification, but its
    hook names only a fragment of `OatFileManager::RunBackgroundVerification`'s
    symbol (its `|` picks the second part on LP64), so it never applies, on a
    device either. Later launches use the cached vdex and do not verify.
  - SmartThings' `:Core` process passes its process name (with a colon) to
    `WebView.setDataDirectorySuffix`, which Gesher's WebView provider rejects
    (`patches/frameworks/base/0782`: a Windows directory component cannot
    hold `:`), Android does not; `:Core` dies, and the main process, a client
    of its content provider, is killed with it. A Gesher fix belongs to the
    WebView provider (map the suffix to a safe directory name).
- **Not covered:** debuggable-runtime hooks; arm64 (translated) frameworks,
  which would need an arm64 layer; a process that also loads ADR 0086's arm64
  stand-in shows two libart.so lines.
- Hooks run where ART calls them, with ART's locks held, as on a device; a
  framework's hook that misbehaves there affects the app as it would on a
  device.
