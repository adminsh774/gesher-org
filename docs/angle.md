# ANGLE: OpenGL ES and EGL over Direct3D 11 (roadmap phase 3)

Android draws with OpenGL ES through EGL: hwui's GL pipeline (SkiaGL) and
apps that use GLES directly. On Windows Gesher uses ANGLE, which implements
EGL 1.5 and OpenGL ES 2.0/3.0 (3.1 on capable hardware) over Direct3D 11.
The build was done on branch `wip/angle`, hwui's GL pipeline on it on
`wip/hwui-gl`; the decision records are [0018](decisions/0018-angle-build.md)
and [0030](decisions/0030-angle-hwui-skiagl.md).

The declared OpenGL ES version (`ro.opengles.version`,
`ConfigurationInfo.reqGlEsVersion`) is not in `app/build.prop`: the system
server sets it at boot from the device Android's default EGL display runs on
(`compat/bionic/egl_gles.cc`): ES 3.0 only on a hardware Direct3D 11 GPU that
gives it, ES 2.0 on WARP (capped at feature level 10_0, so EGL gives no more)
or on a GPU without ES 3 configs. Every process follows the boot's declaration,
and ES 3.1 contexts are refused. Google Play hides apps whose
`<uses-feature android:glEsVersion>` is above it (Chrome asks for 3.0).
[system-features.md](system-features.md#opengl-es-version) has the full policy;
`GlBindingsTest` checks the property against the default display's contexts and
`GL_VERSION`.

## What is built, and how

- **Source**: upstream ANGLE (`chromium.googlesource.com/angle/angle`) at
  `ab6a82e0ed1425316da0ba9a0b1c715a58a0b725`, the commit AOSP's
  `external/angle` was rolled to at android-16.0.0_r4 (its log: "Roll ANGLE
  from 238eaf1dd4d3 to ab6a82e0ed14", merged as 620766820606). AOSP's copy
  adds only Android build files; its Android.bp has no Windows backend.
- **Build** (`compat/angle/build-angle.ps1`, on `windows-2022`): depot_tools at
  the commit ANGLE's DEPS pins (`3accee08`), a shallow `gclient sync
  --nohooks` with `custom_deps` that leave out what the two DLLs never use
  (dEQP/VK-GL-CTS, SwiftShader, Dawn, LLVM, OpenCL, Vulkan layers and tools,
  catapult, Rust crates, image libraries), then only the hooks the build needs:
  Chromium's clang (`tools/clang/scripts/update.py`), `LASTCHANGE`, and
  Chromium's `rc.exe` (downloaded by the SHA-1 in
  `build/toolchain/win/rc/win/rc.exe.sha1` and checked). The runner's Visual
  Studio 2022 and Windows SDK are used (`DEPOT_TOOLS_WIN_TOOLCHAIN=0`).
  `gn gen` with `compat/angle/args.gn` (release, x64, Direct3D 11 only, no
  Vulkan/GL/D3D9/WebGPU/null backends, no tests;
  `angle_force_context_check_every_call`: GL calls take the global EGL mutex
  and a context switch between calls resyncs the calling context's state, so
  contexts current on different threads keep their own state, ADR 0089
  section 6), then `ninja libEGL libGLESv2`.
- **Patches** (`compat/angle/patches/*.patch`): Gesher's fixes to ANGLE's own
  source, applied in name order by `build-angle.ps1` after `gclient sync`
  with `git apply --check` first; a patch that does not apply to
  `ANGLE_COMMIT` fails the build. Each patch's header says why, the sequence
  it fixes and its upstream status; the patches are under ANGLE's BSD license
  and listed in `NOTICES.txt`. Moving `ANGLE_COMMIT` means rebasing them.
  - `0001-forget-last-context-on-destroy.patch` (issue #485):
    `eglDestroyContext` makes the doomed context current inside
    `egl::Display::destroyContext` and switches back without
    `SetContextCurrent`, which resets the display's shared `StateManager11`
    caches (draw framebuffer, executable, vertex array) without recording a
    context switch. With `angle_force_context_check_every_call`, the context
    that made the previous GL call on another thread was then not dirtied
    and its next draw dereferenced a null `Framebuffer11`
    (`libGLESv2.dll+0x1ebea2` at this commit: Moovit's MapLibre maps, one GL
    thread per `GLSurfaceView`). The `DestroyContext` stub now sets the
    global last context to null, so every context is fully dirtied before
    its next call. Tests: `tests/native/egl_context_destroy_test.cc` (track
    40-native-libs, default adapter and WARP) and, through the guest thunks
    and the arm64 translator, `tests/native2/egl_context_destroy_jni.cpp`
    (track 44-native2), both from
    `tests/native/egl_context_destroy_scenarios.h`.
- **Host synchronization bridge** (`compat/angle/gesher_d3d11_context.cpp`):
  the build adds two private DLL exports for Gesher's EGL fence adapter.
  Synchronization submission executes under ANGLE's global GL mutex, with no
  render-state changes or GPU completion waits inside the callback. A second
  export reports exact EGL errors in ANGLE's thread-local state. These exports
  are not APK-visible EGL extensions. Local fences record DXGI completion;
  native fd export waits outside the mutex (ADR 0089 section 3).
- **Output** (artifact `angle-sdk`): `bin/libEGL.dll`, `bin/libGLESv2.dll`,
  `lib/libEGL.dll.lib`, `lib/libGLESv2.dll.lib` (import libraries),
  `include/{EGL,GLES,GLES2,GLES3,KHR}`, `NOTICES.txt` and `ANGLE_COMMIT.txt`.
  The DLLs link the CRT and Chromium's libc++ statically and need only
  Windows' `d3d11.dll`, `dxgi.dll` and `d3dcompiler_47.dll`.
- **Cache**: `angle.yml` caches `angle-sdk` under
  `angle-sdk-<commit>-<hash of compat/angle build inputs>`; a hit skips the
  checkout and build entirely (the cache entry is a few MB).
- **Probe** (`probes/angle/angle_probe.c`): built on Linux with Gesher's
  llvm-mingw (`-Wall -Wextra -Werror`), linked against the import libraries.
  It opens an EGL display with `EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE` on the
  hardware adapter, falling back to WARP (`--warp` forces WARP), chooses an
  RGBA8 ES 3 pbuffer config, creates a 64x64 pbuffer and an ES 3.0 context,
  compiles and links GLSL ES 3.00 shaders, draws a colored quad and a
  textured quad (a 2x2 `GL_RGBA8` texture, nearest filtering) from a vertex
  array, reads the pixels back with `glReadPixels` and checks every pixel;
  "all passed (D3D11 hardware|WARP)" when everything holds.
- **CI**: `.github/workflows/angle.yml` (push to `wip/angle` on its inputs,
  workflow_dispatch, workflow_call): job `build` (Windows, cached), job
  `probe-build` (Linux: llvm-mingw, uploads artifact `angle` = the two DLLs,
  `ANGLE-NOTICES.txt` and `angle_probe.exe`), and, when the workflow runs on
  its own, job `probe` on windows-2022 and windows-2025. ci.yml runs it as job
  `angle`; `test` and `package` need it and download artifact `angle` into
  `dist`; `tests/windows/tracks/31-angle.ps1` runs the probe twice (default
  device, then `--warp`).
- **Installer**: `tools/package/gesher.iss` installs `libEGL.dll` and
  `libGLESv2.dll` next to `dalvikvm.exe` and `ANGLE-NOTICES.txt` into
  `licenses\`; the package job checks the three files are installed.
- **What the per-call context check costs** (measured 2026-11-20 on an Intel
  UHD Graphics 770 with a native program over the DLLs, against the build
  before it): `glUniform1f` 11.6 to 21 ns a call with it, 11.5 to 12.4 ns
  without; a frame of 500 draws (a uniform, a texture bind and a draw each)
  0.48 to 0.69 ms either way; two threads drawing with contexts of their own
  at the same time 21 to 23 ns a call and 0.8 to 1.0 ms a frame, where the
  build without it crashed. Not a bottleneck for Firefox's compositor (a
  frame's read-back alone takes 3 to 9 ms).

## hwui's SkiaGL pipeline on ANGLE

The decision record is [0030](decisions/0030-angle-hwui-skiagl.md).

- **Skia's Ganesh GL backend** (`cmake/aosp/skia.cmake`): Ganesh's sources
  from libskia's `android` variant (`src/gpu`, `src/text/gpu`,
  `src/sksl/codegen`; no Vulkan, AHardwareBuffer or Skia's EGL factory),
  `SK_GANESH` and `SK_GL` in the generated SkUserConfig.h.
  `GrGLMakeNativeInterface` (`compat/hwui/gl/GrGLMakeNativeInterface_angle.cc`)
  assembles the OpenGL ES interface from `libGLESv2.dll` next to the
  executable (else ANGLE's `eglGetProcAddress`). `probes/graphics/skia_gl_probe.cc`
  draws shapes, text and a bitmap with Ganesh on a pbuffer and compares them
  with Skia's CPU raster backend.
- **hwui's GL pipeline** (`cmake/aosp/hwui.cmake`): the device's
  `SkiaOpenGLPipeline`, `SkiaGpuPipeline`, `EglManager`, `GLUtils`,
  `SkiaProfileRenderer` and pipeline headers in the host hwui;
  `compat/hwui/gl/RenderThread.cpp` (the host's RenderThread plus the
  device's GL context: an EglManager, a GrDirectContext over ANGLE).
- **EGL/GLES for hwui** (`compat/hwui/gl/angle_gl.cc`): the functions hwui
  calls, defined in dalvikvm and resolved in ANGLE on first use; displays,
  configs and window surfaces through `compat/bionic/egl_gles.cc`
  (`gesher/egl_angle.h`), as for an app's .so: Android's default display is
  ANGLE's Direct3D 11 device (hardware, else WARP; `GESHER_EGL_DEVICE=warp`),
  the window surface is ANGLE's swap chain on the Gesher window's HWND, and
  the window's own `WM_PAINT` is off while it exists. hwui is compiled with
  Android's EGL native types (`EGLNativeWindowType` is `ANativeWindow*`).
  `eglBeginFrame` does nothing; `EGL_KHR_swap_buffers_with_damage` (which
  EglManager requires) falls back to `eglSwapBuffers` when ANGLE lacks it.
- **Choosing it**: SkiaCpu remains the default for all processes. Explicit
  `GESHER_HWUI_RENDERER=auto` tries recognized D3D11 hardware (including
  Intel integrated graphics). Qualification
  requires a real GrDirectContexts::MakeGL to succeed, not merely an assembled
  GrGLInterface. A failed probe falls back to SkiaCpu *before* HWUI starts.
  Default windowed and headless processes avoid a GPU probe. In auto mode, WARP,
  Microsoft Basic Render Driver, missing ANGLE or other software/unknown
  devices fall back to SkiaCpu. `GESHER_HWUI_RENDERER=skiacpu|skiagl|auto` and
  `debug.hwui.renderer` (unless overridden by the environment)
  retain explicit choices; `skiagl` can use WARP for diagnosis.
  See [automatic GPU selection](hwui-auto-gpu.md) for details and limitations.
- **Reading it back**: `com.gesher.app.graphics.GraphicsDebug` (gesher-app):
  `renderer()`, `rendererDetail()`, `captureComposed(hwnd)` (PrintWindow
  with `PW_RENDERFULLCONTENT`: what DWM composed, the swap chain included),
  `setGlReadback(true)` / `GESHER_HWUI_GL_READBACK=1` and `lastGlFrame(hwnd)`
  (glReadPixels of each window frame just before `eglSwapBuffers`).
  `NativeWindow.capture()` and `readBackBuffer()` show the CPU back buffer,
  which GL frames do not update.

## GPU readback for child surfaces and layered popups

When GLES draws into a SurfaceView, SurfaceTexture or ImageReader instead of
a top-level HWND, ANGLE's reverse-row and BGRA readback extensions can
write directly into the native consumer buffer without a staging image.
Other formats and devices retain a clipped fallback. Layered popups reuse
their conversion buffers. This still performs a synchronous GPU-to-CPU
transfer; see the [readback audit](research/egl-readback-performance-2026-11-16.md).

## Java apps: android.opengl and EGL10/GL10

The framework's Java bindings, what GLSurfaceView and apps' renderers call
(`javax.microedition.khronos.egl.EGL10` and `opengles.GL10`, which are
`com.google.android.gles_jni.EGLImpl`/`GLImpl`; `android.opengl.EGL14`,
`EGL15`, `EGLExt`, `GLES10`-`GLES32` and their extensions, `GLUtils`, `ETC1`,
`Visibility`), are built from core/jni as they are (`cmake/aosp/opengl.cmake`,
target `gesher_opengl` in dalvikvm), with libETC1
(frameworks/native `opengl/libs/ETC1`, added to the sparse checkout).

- **JNI**: their tables register System V entries
  (`patches/frameworks/base/0760-gl-sysv-jni-tables.patch`, made by
  `tools/jni-sysv-patch.py <frameworks/base> gl`, which also adds the
  `core_jni_helpers.h` include these glgen files lack). libandroid_runtime's
  table (`compat/framework/android_runtime.cc`, row `gesher_opengl`) runs
  AndroidRuntime.cpp's registrations of them (`compat/opengl/opengl_jni.cc`:
  `register_gesher_opengl`).
- **EGL and GLES in the executable**: the sources call `eglXxx`/`glXxx` as
  code linked against libEGL and libGLESv*. `compat/hwui/gl/angle_gl.cc`
  (hwui's) and `compat/opengl/opengl_jni.cc` define those with Android's
  meanings; `compat/opengl/gen_gl_forwarders.py` generates every other
  function the Khronos headers declare (1100-odd) as a Microsoft-ABI function
  that calls ANGLE's entry point, resolved on first call (`gesher_egl_proc`;
  a missing one aborts with `gesher OpenGL ES: ANGLE does not provide ...`).
  GLsizeiptr/GLintptr, `long` (32 bits) under mingw with AOSP's
  khrplatform.h, are passed to ANGLE widened to 64 bits. The sources are
  compiled with hwui's `EGL/eglplatform.h` (`EGLNativeWindowType` is
  `ANativeWindow*`); libgui's `GLConsumer.h` and libEGL's private `display.h`
  are `compat/opengl/include`'s (`egl_get_init_count` is 1 for a display).
- **Android's meanings**, the same as an app's .so gets (`egl_gles.cc`):
  `eglGetDisplay` and `eglGetPlatformDisplay(EXT)` for
  `EGL_PLATFORM_ANDROID_KHR` give the default display (ANGLE's Direct3D 11
  device, hardware else WARP; `GESHER_EGL_DEVICE=warp`); `eglChooseConfig`
  and `eglGetConfigAttrib` know Android's attributes; a window surface takes
  the Surface's ANativeWindow: a Gesher window's (a Win32Surface, an HWND)
  gets ANGLE's swap chain, a SurfaceView's or a SurfaceTexture's (a
  QueueSurface, `compat/media/surface`) a hidden helper window whose frames
  `eglSwapBuffers` reads back and posts to it (`egl_child_surface.cc`,
  surfaces track). GLSurfaceView's SurfaceHolder Surface is the SurfaceView's.
- **SurfaceTexture**: EGL10's and EGL14's `eglCreateWindowSurface` with a
  SurfaceTexture make, on the device, a Surface on its BufferQueue producer;
  here `_eglCreateWindowSurfaceTexture` is replaced
  (`opengl_jni.cc`) by the Surface path with a `new Surface(SurfaceTexture)`
  (its QueueSurface), so libgui's producer is never asked for.
- **Test**: `tests/dex-graphics/gesher/GlBindingsTest.java`
  (`tests/windows/tracks/31-angle.ps1`, on WARP): EGL10 with an ES 2 context
  on a pbuffer, GLES20 shaders drawing a quad read back with glReadPixels,
  `GLUtils.texImage2D` of a Bitmap drawn as a texture, GL10 on an ES 1
  context, an EGL10 window surface on a Win32 window's Surface (one frame
  swapped, read back with PrintWindow `PW_RENDERFULLCONTENT`), and window
  surfaces on a Surface over a SurfaceTexture (EGL10) and on the
  SurfaceTexture itself (EGL10, EGL14), whose frames reach it
  (`onFrameAvailable`).

## macOS: the EGL adapter over ANGLE-Metal (Phase 3 slice 2)

`compat/angle/egl_mac/` (`gesher_egl_mac.h`, `gesher_egl_mac.m`) is the macOS
counterpart of `egl_angle.h`'s job: Android's EGL requests, made satisfiable
by ANGLE's Metal backend. It does not replace ANGLE's entry points; it filters
what goes into them.

- **Display**: `eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, type=METAL)`,
  initialized once, reference counted.
- **Window**: `EGLNativeWindowType` is a `CALayer*`. Gesher always passes a
  `CAMetalLayer` it created (BGRA8, `framebufferOnly = NO` so `glReadPixels`
  and blits can read the drawable, `drawableSize` = points x scale), so ANGLE
  adopts it instead of adding a sublayer of its own.
- **Config relaxations**: Android-only attributes (`EGL_RECORDABLE_ANDROID`,
  `EGL_FRAMEBUFFER_TARGET_ANDROID`) are dropped, renderable/conformant bits are
  masked to ES 2/3, and if nothing matches a fixed ladder is tried (no MSAA;
  stencil 0; depth 16; alpha 0). The step used is returned to the caller.
- **Version ceiling**: ANGLE-Metal is ES 3.0. A 3.1 or 3.2 context request is
  refused with `EGL_BAD_MATCH`, as on Windows.
- **Threads (Core Animation)**: layer creation and resize, and window-surface
  create/destroy, run on the main queue (the adapter hops with `dispatch_sync`;
  no hop when already on main). Callers must not hold a lock the main thread can
  wait for, and the main run loop must be serviced. Drawing and
  `eglSwapBuffers` run on any thread. Each header declaration carries a
  `[any]` / `[main*]` label.
- **Probe**: `probes/angle/angle_egl_mac_probe.m` walks display, an
  Android-style config request, the ES 3.1 refusal, layer, window surface,
  clear + readback, swap, resize, and a surface create from a background thread
  (the hop). The `macos-build` job runs it best effort and records
  `angle.egl_mac.*` lines in the job summary: a hosted runner's GPU is
  paravirtual, so steps it cannot do print `unavailable (...)` rather than fail.

### Interop, fences, formats (Phase 3 slices 3 and 4)

`gesher_egl_mac_interop.h/.m` next to the adapter; probe
`probes/angle/angle_egl_mac_interop_probe.m` (CI step "angle_egl_mac_interop_probe",
best effort like the others). The header's design block is the contract; the
decisions:

- **One producer per image.** The guest's `eglCreateImageKHR(EGL_NATIVE_BUFFER_ANDROID)`
  is resolved by the adapter to a Gesher buffer (an IOSurface); ANGLE only ever
  receives `EGL_METAL_TEXTURE_ANGLE` (0x34A7) over an `MTLTexture` that views the
  IOSurface, created on ANGLE's own device (`EGL_ANGLE_device_metal`). The
  `EGL_IOSURFACE_ANGLE` pbuffer route is a different producer and is not used.
  In-process only: no Mach port or IOSurface-ID round trip.
- **Lifetime.** The image retains the IOSurface and the texture;
  `eglDestroyImageKHR` (`gesher_egl_mac_image_destroy`) is the release point.
- **Pixel formats** are fixed at allocation (table in the .m, printed as
  `angle.egl_mac.caps.format.*`): RGBA8, RGBX8, BGRA8 (private), RGBA16F, R8,
  RGB10A2 zero-copy; RGB888 and RGB565 fallback only; YUV unsupported (one
  plane per Metal-texture image). A view with a different pixel format than the
  surface is refused (negative control), never reinterpreted.
- **Fences.** The adapter makes one `MTLSharedEvent` per slot, each use takes the
  next value; `EGL_ANGLE_metal_shared_event_sync` (`EGL_SYNC_METAL_SHARED_EVENT_ANGLE`
  with our event and value) puts the signal into the GL stream; a pipe fd (or an
  `on_signal` callback, for `SignalSyncFence`) fires at that value. Per-slot event,
  per-frame value and fd. `dup` = `eglDupNativeFenceFDANDROID`. An imported fd is
  waited on the CPU before more GL is issued; a GPU-side wait and fd merge
  (`SYNC_IOC_MERGE`) are not built here and stay in `fence_darwin.cc`.
- **One context.** Share groups are refused (`EGL_BAD_MATCH`, logged, counted):
  ANGLE-Metal contexts are unshared on macOS. A context is current on one thread at
  a time; hand-off is `gesher_egl_mac_context_handoff_release` (glFlush + release)
  then `eglMakeCurrent` on the new thread. GL-touching helpers fail without a
  current context.
- **Fallback.** `glTexImage2D` / `glReadPixels` through the IOSurface, logged on
  first use (`angle.egl_mac.fallback`), counted, context thread only.
- **`GL_OES_EGL_image_external`.** ANGLE is not patched.
  `gesher_egl_mac_rewrite_external_shader` rewrites `samplerExternalOES` to
  `sampler2D` and comments out the `#extension GL_OES_EGL_image_external[_essl3]`
  line, only for shaders that use the sampler. It does not do the texture
  matrix or YUV conversion (the decode path's job), and `GL_TEXTURE_EXTERNAL_OES`
  as a bind target still has to be mapped to `GL_TEXTURE_2D` by the caller.
- **GLES1.** `gesher_egl_mac_report_gles1_gaps` lists entry points
  `eglGetProcAddress` cannot resolve, classified hard-error (fixed-function
  drawing) vs warn (state/queries). Checked at run time against the built ANGLE;
  not yet cross-checked against chromium/8127's GLES1 sources.
- **Frame pacing** (CVDisplayLink 120 Hz -> AChoreographer, 60 Hz kqueue
  fallback) is composer work: the probe only notes it.

Open: whether the hosted runner's paravirtual GPU accepts IOSurface-backed
textures, RGBA16F and RGB10A2 views is exactly what the probe's summary
records; lines that print `unavailable` are data, not a pass.

## Licensing

ANGLE is under a BSD 3-clause license. The DLLs also contain zlib (zlib
license), abseil (Apache 2.0), Chromium's libc++/libc++abi (Apache 2.0 with
LLVM exception) and ANGLE's own `src/**/third_party` code (xxhash and others,
BSD/MIT-style). `build-angle.ps1` gathers every one of those license files
into `NOTICES.txt`, shipped as `ANGLE-NOTICES.txt` and installed as
`licenses\ANGLE-NOTICES.txt`, which satisfies the binary-redistribution
notice requirements. All of these are compatible with Gesher's Apache 2.0.

## Status

### Done and CI-verified

- **ANGLE builds from source in CI**: angle run 39987335568 (first build,
  cache miss): `gclient sync` about 2 minutes, `ninja libEGL libGLESv2` 565
  edges in 7 minutes on windows-2022, the whole job 10 minutes;
  `libGLESv2.dll` 5.3 MB, `libEGL.dll` 0.5 MB. angle run 39988938192 rebuilt
  it after a `build-angle.ps1` change (NOTICES.txt filter).
- **The probe passes on windows-2022 and windows-2025**, on both devices
  (angle runs 39987335568 and 39988938192, job `probe`): `GL_RENDERER` is
  `ANGLE (Microsoft, Microsoft Basic Render Driver (0x0000008C) Direct3D11
  vs_5_0 ps_5_0, D3D11-10.0.20348.5756)` (26100 on windows-2025),
  `GL_VERSION` `OpenGL ES 3.0.0 (ANGLE 2.1.1 git hash: ab6a82e0ed14)`, EGL
  1.5; "2048 yellow, 2048 textured, 0 other pixels", "all passed (D3D11
  hardware)" and "all passed (D3D11 WARP)". The runners have no GPU: their
  "hardware" adapter is the Microsoft Basic Render Driver, itself WARP.
- **In ci.yml** (ci run 39990699626 on wip/angle, all green; job `angle` hit
  the cache, 19 s): `PASS  angle: EGL on D3D11, GLES 3 shaders, draw,
  glReadPixels` and `PASS  angle: the same on WARP` on windows-2022 and
  windows-2025, every earlier check still passing; the package job installed
  `libEGL.dll`, `libGLESv2.dll` and `licenses\ANGLE-NOTICES.txt` (`PASS
  installer: installs, runs Hello and gesher-app, uninstalls`).

- **Skia's Ganesh GL over ANGLE** (ci run 40045622565 on 742d0d3 and ci run
  40047748570 on 3c38798, both runners): `PASS  angle: Skia Ganesh GL over
  ANGLE (WARP), the same pixels as the CPU raster backend`.
- **hwui's SkiaGL pipeline into a Win32 window** (same runs, both runners;
  `tests/dex-graphics/gesher/HardwareRendererGlTest.java`,
  `tests/windows/tracks/31-angle.ps1`): a RenderNode tree (a white and
  magenta root, a cyan child node through `drawRenderNode`, text in a font
  file's Typeface, a 16x16 bitmap scaled 2x) rendered by HardwareRenderer
  with the CPU pipeline, which saves its frame, then with SkiaGL in another
  process; the GL frame read back with glReadPixels and from the window
  (PrintWindow, `PW_RENDERFULLCONTENT`) equals the CPU frame: 0 pixels
  differ by more than 2 outside the text, and the text has the same 473 dark
  pixels. `GL_RENDERER` `ANGLE (Microsoft, Microsoft Basic Render Driver
  (0x0000008C) Direct3D11 vs_5_0 ps_5_0, D3D11-10.0.20348.5756)` (26100 on
  windows-2025), `OpenGL ES 3.0.0 (ANGLE 2.1.1 git hash: ab6a82e0ed14)`, EGL
  1.5 (EglManager asks for ES 2; ANGLE gives 3.0).
  - `PASS  dalvikvm: HardwareRenderer: the CPU pipeline's frame (child node, text, bitmap) for the SkiaGL comparison`
  - `PASS  dalvikvm: HardwareRenderer: SkiaGL over ANGLE (WARP) into the Win32 window, the same frame as the CPU pipeline`
    (`GESHER_HWUI_RENDERER=skiagl`, `GESHER_EGL_DEVICE=warp`)
  - `PASS  dalvikvm: HardwareRenderer: SkiaGL chosen by debug.hwui.renderer, on ANGLE's default device, the same frame`
    (`debug.hwui.renderer=skiagl` in `$ANDROID_ROOT/build.prop`)
  - `PASS  dalvikvm: HardwareRenderer: skiagl without ANGLE falls back to the CPU pipeline, the same frame`
    (dalvikvm without the two DLLs next to it)
  - every earlier check still passes (80 top-level PASS lines per runner,
    75 before), the installer too.

### Not done (next steps)

- **An Activity's UI on GL**: the window path for an Activity (the graphics
  track's IWindowSession, `wip/graphics`) presents ThreadedRenderer's frames
  with the CPU pipeline. With SkiaGL chosen, ViewRootImpl's Surface is a
  Win32Surface too, so EglManager's window surface should work unchanged:
  to verify once that path is merged (run gesher-app with
  `GESHER_HWUI_RENDERER=skiagl` and read the window back with
  `GraphicsDebug.captureComposed`).
- Not on GL: TextureView layers (DeferredLayerUpdater stands in and aborts),
  hardware bitmaps (`Bitmap.Config.HARDWARE`), HardwareBufferRenderer,
  WebView functors, the persistent shader cache and the device's GPU memory
  budget (Ganesh's default cache limit). Vulkan is not built.
- Java apps' GL (above): a frame drawn into a SurfaceView's or a
  SurfaceTexture's surface is read back with glReadPixels at each swap and
  copied (the surfaces track's child surfaces), not shared with the window's
  swap chain; `SurfaceTexture.updateTexImage` latches the newest frame into
  the app's `GL_TEXTURE_EXTERNAL_OES` texture through an EGLImage of a
  Direct3D 11 texture holding its pixels (docs/graphics.md, "SurfaceTexture in
  OpenGL ES"), one upload per latched frame. Native fences are implemented by
  Gesher's EGL adapter (ADR 0089); other Android-only EGL extensions such as
  `eglPresentationTimeANDROID` still reach ANGLE's exports and may fail on the
  Direct3D 11 backend.
- The runners report OpenGL ES 3.0 on both devices; ES 3.1 and hwui on a
  real GPU through this build are unverified.
- `gclient sync` still fetches `buildtools/reclient` (~470 MB, a CIPD
  package that `custom_deps` does not drop); harmless, only on a cache miss.
