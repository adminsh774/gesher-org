// gesher: libandroid.so for an app's ELF libraries: the NDK's non-graphics
// platform APIs as System V entry points in the bionic shim's symbol table
// (an app's `DT_NEEDED libandroid.so` is satisfied symbol by symbol, like
// libc.so), implemented over what Gesher already runs: libandroidfw and the
// framework's AssetManager natives (android_util_AssetManager.cpp), libutils'
// Looper (over gesher-base's epoll and eventfd), and androidfw's ObbFile.
// Linked into dalvikvm (compat/bionic/jni.cmake), where the framework's
// natives are.
//
// What is here, after frameworks/base/native/android:
//  - AAssetManager_fromJava / AAssetManager_open/openDir, AAsset_*,
//    AAssetDir_*: assets of the APK through the Java AssetManager's native
//    AssetManager2 (the .so's JNIEnv is the bridge's proxy; the real one is
//    behind it).
//  - AConfiguration_*: a ResTable_config, as on Android; fromAssetManager
//    reads the AssetManager2's configuration.
//  - ALooper_*: libutils' Looper itself (an ALooper* is a Looper*, as on
//    Android); ALooper_addFd's System V callback is wrapped in a
//    LooperCallback that sets up the thread for loaded code first.
//  - ASensorManager: the shared Windows sensor hub (compat/devices/sensors_ndk.cc).
//  - ATrace_*: tracing is off (no-ops; isEnabled is false).
//  - APerformanceHint_* / AWorkDuration_* / ASessionCreationConfig_*:
//    performance hint service is unavailable (APerformanceHint_getManager
//    returns nullptr, APerformanceHint_isFeatureSupported returns false, and
//    session calls fail with EINVAL/ENOTSUP).
//  - AStorageManager / AObbScanner: OBB files are scanned with androidfw's
//    ObbFile; mounting is not supported (the callback reports
//    AOBB_STATE_ERROR_INTERNAL from another thread, as the platform reports
//    asynchronously).
//  - ASharedMemory_create/getSize/setProt over gesher-base's sealable memfds.
//  - ANativeWindow_fromSurface/toSurface over libandroid_runtime's (with the
//    runtime's JNIEnv); the other ANativeWindow_* are in libandroid_window.cc
//    and EGL/GLES in egl_gles.cc.
//  - ANativeActivity_*, AInputQueue_*/AInputEvent_* and AChoreographer_* are
//    in native_activity.cc and choreographer.cc.

#include "extra_bionic.h"
#include "jni_bridge.h"
#include "shim_internal.h"
#include "surface_control.h"

#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>

#include <android/asset_manager.h>
#include <android_runtime/android_util_AssetManager.h>
#include <android-base/properties.h>
#include <androidfw/Asset.h>
#include <androidfw/AssetDir.h>
#include <androidfw/AssetManager2.h>
#include <androidfw/MutexGuard.h>
#include <androidfw/ObbFile.h>
#include <androidfw/ResourceTypes.h>
#include <utils/Looper.h>

#include <errno.h>
#include <fcntl.h>
#if defined(_WIN32)
#include <io.h>
#endif
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// libandroid_runtime's (native_window_jni.cpp, android_view_Surface.cpp's
// ANativeWindow_toSurface: compat/hwui/window/window_jni.cc), Microsoft ABI.
struct ANativeWindow;
struct APerformanceHintManager;
struct APerformanceHintSession;
struct ASurfaceControl;
extern "C" ANativeWindow* ANativeWindow_fromSurface(JNIEnv* env, jobject surface);
extern "C" jobject ANativeWindow_toSurface(JNIEnv* env, ANativeWindow* window);

namespace gesher::bionic {

void RegisterNdkSensors();  // compat/devices/sensors_ndk.cc

namespace {

using android::Asset;
using android::AssetDir;
using android::AssetManager2;
using android::Looper;
using android::ResTable_config;
using android::ScopedLock;

void LogOnce(std::atomic<bool>* said, const char* what) {
  if (!said->exchange(true)) {
    std::fprintf(stderr, "gesher libandroid: %s\n", what);
    std::fflush(stderr);
  }
}

// --- AAssetManager, AAsset, AAssetDir ---------------------------------------------

struct NdkAsset {
  std::unique_ptr<Asset> asset;
};
struct NdkAssetDir {
  std::unique_ptr<AssetDir> dir;
  size_t index = 0;
  android::String8 cached_name;
};

android::Guarded<AssetManager2>* GuardedOf(AAssetManager* am) {
  return android::AssetManagerForNdkAssetManager(am);
}

AAssetManager* BIONIC_SYSV AssetManagerFromJava(JNIEnv* env, jobject am) {
  return android::NdkAssetManagerForJavaObject(RealJniEnv(env), am);
}

NdkAsset* BIONIC_SYSV AssetManagerOpen(AAssetManager* am, const char* name, int mode) {
  Asset::AccessMode access;
  switch (mode) {
    case 0: access = Asset::ACCESS_UNKNOWN; break;    // AASSET_MODE_UNKNOWN
    case 1: access = Asset::ACCESS_RANDOM; break;     // AASSET_MODE_RANDOM
    case 2: access = Asset::ACCESS_STREAMING; break;  // AASSET_MODE_STREAMING
    case 3: access = Asset::ACCESS_BUFFER; break;     // AASSET_MODE_BUFFER
    default: return nullptr;
  }
  if (am == nullptr || name == nullptr) return nullptr;
  ScopedLock<AssetManager2> locked(*GuardedOf(am));
  std::unique_ptr<Asset> asset = locked->Open(name, access);
  if (asset == nullptr) return nullptr;
  return new NdkAsset{std::move(asset)};
}

NdkAssetDir* BIONIC_SYSV AssetManagerOpenDir(AAssetManager* am, const char* name) {
  if (am == nullptr || name == nullptr) return nullptr;
  ScopedLock<AssetManager2> locked(*GuardedOf(am));
  std::unique_ptr<AssetDir> dir = locked->OpenDir(name);
  if (dir == nullptr) return nullptr;
  auto* d = new NdkAssetDir();
  d->dir = std::move(dir);
  return d;
}

// Regular files only, as AOSP's: directories are never reported.
const char* BIONIC_SYSV AssetDirGetNextFileName(NdkAssetDir* d) {
  size_t max = d->dir->getFileCount();
  while (d->index < max && d->dir->getFileType(d->index) != android::kFileTypeRegular) ++d->index;
  if (d->index >= max) return nullptr;
  d->cached_name = d->dir->getFileName(d->index++);
  return d->cached_name.c_str();
}
void BIONIC_SYSV AssetDirRewind(NdkAssetDir* d) { d->index = 0; }
void BIONIC_SYSV AssetDirClose(NdkAssetDir* d) { delete d; }

int BIONIC_SYSV AssetRead(NdkAsset* a, void* buf, size_t n) {
  return static_cast<int>(a->asset->read(buf, n));
}
int64_t BIONIC_SYSV AssetSeek(NdkAsset* a, int64_t offset, int whence) {
  return a->asset->seek(offset, whence);
}
void BIONIC_SYSV AssetClose(NdkAsset* a) {
  a->asset->close();
  delete a;
}
const void* BIONIC_SYSV AssetGetBuffer(NdkAsset* a) { return a->asset->getBuffer(false); }
int64_t BIONIC_SYSV AssetGetLength(NdkAsset* a) { return a->asset->getLength(); }
int64_t BIONIC_SYSV AssetGetRemainingLength(NdkAsset* a) {
  return a->asset->getRemainingLength();
}
// An fd on the APK at the (stored) asset's offset; -1 for a compressed one.
int BIONIC_SYSV AssetOpenFileDescriptor(NdkAsset* a, int64_t* start, int64_t* length) {
  off64_t s = 0, l = 0;
  int fd = a->asset->openFileDescriptor(&s, &l);
  *start = s;
  *length = l;
  return fd;
}
int BIONIC_SYSV AssetIsAllocated(NdkAsset* a) { return a->asset->isAllocated() ? 1 : 0; }

// --- AConfiguration ------------------------------------------------------------------

ResTable_config* BIONIC_SYSV ConfigurationNew() {
  auto* c = new ResTable_config();
  std::memset(c, 0, sizeof(*c));
  return c;
}
void BIONIC_SYSV ConfigurationDelete(ResTable_config* c) { delete c; }
void BIONIC_SYSV ConfigurationFromAssetManager(ResTable_config* out, AAssetManager* am) {
  std::memset(out, 0, sizeof(*out));
  if (am == nullptr) return;
  ScopedLock<AssetManager2> locked(*GuardedOf(am));
  const auto& configs = locked->GetConfigurations();
  if (!configs.empty()) std::memcpy(out, &configs[0], sizeof(*out));
}
void BIONIC_SYSV ConfigurationCopy(ResTable_config* dst, const ResTable_config* src) { *dst = *src; }
int32_t BIONIC_SYSV ConfigurationDiff(const ResTable_config* a, const ResTable_config* b) {
  return static_cast<int32_t>(a->diff(*b));
}
int32_t BIONIC_SYSV ConfigurationMatch(const ResTable_config* base, const ResTable_config* req) {
  return base->match(*req) ? 1 : 0;
}
int32_t BIONIC_SYSV ConfigurationIsBetterThan(const ResTable_config* base,
                                              const ResTable_config* test,
                                              const ResTable_config* req) {
  return base->isBetterThan(*test, req) ? 1 : 0;
}

#define CONFIG_FIELD(Name, field)                                                          \
  int32_t BIONIC_SYSV ConfigGet##Name(const ResTable_config* c) { return c->field; }     \
  void BIONIC_SYSV ConfigSet##Name(ResTable_config* c, int32_t v) {                        \
    c->field = static_cast<decltype(c->field)>(v);                                         \
  }
CONFIG_FIELD(Mcc, mcc)
CONFIG_FIELD(Mnc, mnc)
CONFIG_FIELD(Orientation, orientation)
CONFIG_FIELD(Touchscreen, touchscreen)
CONFIG_FIELD(Density, density)
CONFIG_FIELD(Keyboard, keyboard)
CONFIG_FIELD(Navigation, navigation)
CONFIG_FIELD(SdkVersion, sdkVersion)
CONFIG_FIELD(ScreenWidthDp, screenWidthDp)
CONFIG_FIELD(ScreenHeightDp, screenHeightDp)
CONFIG_FIELD(SmallestScreenWidthDp, smallestScreenWidthDp)
#undef CONFIG_FIELD

// Fields packed with others: (mask, shift) within a byte.
#define CONFIG_BITS(Name, field, mask, shift)                                                \
  int32_t BIONIC_SYSV ConfigGet##Name(const ResTable_config* c) {                            \
    return (c->field & (mask)) >> (shift);                                                   \
  }                                                                                          \
  void BIONIC_SYSV ConfigSet##Name(ResTable_config* c, int32_t v) {                          \
    c->field = static_cast<decltype(c->field)>((c->field & ~(mask)) | ((v << (shift)) & (mask))); \
  }
CONFIG_BITS(KeysHidden, inputFlags, ResTable_config::MASK_KEYSHIDDEN, 0)
CONFIG_BITS(NavHidden, inputFlags, ResTable_config::MASK_NAVHIDDEN, ResTable_config::SHIFT_NAVHIDDEN)
CONFIG_BITS(ScreenSize, screenLayout, ResTable_config::MASK_SCREENSIZE, 0)
CONFIG_BITS(ScreenLong, screenLayout, ResTable_config::MASK_SCREENLONG, ResTable_config::SHIFT_SCREENLONG)
CONFIG_BITS(LayoutDirection, screenLayout, ResTable_config::MASK_LAYOUTDIR, ResTable_config::SHIFT_LAYOUTDIR)
CONFIG_BITS(ScreenRound, screenLayout2, ResTable_config::MASK_SCREENROUND, 0)
CONFIG_BITS(UiModeType, uiMode, ResTable_config::MASK_UI_MODE_TYPE, 0)
CONFIG_BITS(UiModeNight, uiMode, ResTable_config::MASK_UI_MODE_NIGHT, ResTable_config::SHIFT_UI_MODE_NIGHT)
#undef CONFIG_BITS

void BIONIC_SYSV ConfigGetLanguage(const ResTable_config* c, char* out) {
  out[0] = c->language[0];
  out[1] = c->language[1];
}
void BIONIC_SYSV ConfigSetLanguage(ResTable_config* c, const char* in) {
  c->language[0] = in != nullptr ? in[0] : 0;
  c->language[1] = in != nullptr ? in[1] : 0;
}
void BIONIC_SYSV ConfigGetCountry(const ResTable_config* c, char* out) {
  out[0] = c->country[0];
  out[1] = c->country[1];
}
void BIONIC_SYSV ConfigSetCountry(ResTable_config* c, const char* in) {
  c->country[0] = in != nullptr ? in[0] : 0;
  c->country[1] = in != nullptr ? in[1] : 0;
}

// --- ALooper ----------------------------------------------------------------------------

using SysvLooperFunc = int(BIONIC_SYSV*)(int fd, int events, void* data);

class SysvLooperCallback : public android::LooperCallback {
 public:
  explicit SysvLooperCallback(SysvLooperFunc fn) : fn_(fn) {}
  int handleEvent(int fd, int events, void* data) override {
    gesher::elf::SetupThreadTls();  // the callback is loaded code
    return fn_(fd, events, data);
  }

 private:
  SysvLooperFunc fn_;
};

Looper* L(void* looper) { return static_cast<Looper*>(looper); }

void* BIONIC_SYSV LooperForThread() { return Looper::getForThread().get(); }
void* BIONIC_SYSV LooperPrepare(int opts) { return Looper::prepare(opts).get(); }
void BIONIC_SYSV LooperAcquire(void* looper) {
  L(looper)->incStrong(reinterpret_cast<void*>(&LooperAcquire));
}
void BIONIC_SYSV LooperRelease(void* looper) {
  L(looper)->decStrong(reinterpret_cast<void*>(&LooperAcquire));
}
int BIONIC_SYSV LooperPollOnce(int timeout, int* fd, int* events, void** data) {
  android::sp<Looper> looper = Looper::getForThread();
  if (looper == nullptr) return -4;  // ALOOPER_POLL_ERROR
  DeliverPendingSignals();
  return looper->pollOnce(timeout, fd, events, data);
}
int BIONIC_SYSV LooperPollAll(int timeout, int* fd, int* events, void** data) {
  android::sp<Looper> looper = Looper::getForThread();
  if (looper == nullptr) return -4;
  DeliverPendingSignals();
  return looper->pollAll(timeout, fd, events, data);
}
void BIONIC_SYSV LooperWake(void* looper) { L(looper)->wake(); }
int BIONIC_SYSV LooperAddFd(void* looper, int fd, int ident, int events, SysvLooperFunc callback,
                            void* data) {
  android::sp<android::LooperCallback> cb;
  if (callback != nullptr) cb = android::sp<SysvLooperCallback>::make(callback);
  return L(looper)->addFd(fd, ident, events, cb, data);
}
int BIONIC_SYSV LooperRemoveFd(void* looper, int fd) { return L(looper)->removeFd(fd); }

// --- ATrace: tracing is off ------------------------------------------------------------------------

bool BIONIC_SYSV TraceIsEnabled() { return false; }
void BIONIC_SYSV TraceBeginSection(const char*) {}
void BIONIC_SYSV TraceEndSection() {}
void BIONIC_SYSV TraceAsyncSection(const char*, int32_t) {}
void BIONIC_SYSV TraceSetCounter(const char*, int64_t) {}

// --- AStorageManager, AObbScanner ---------------------------------------------------------------

struct StorageManager {
  int unused;
};
using SysvObbCallback = void(BIONIC_SYSV*)(const char* filename, int32_t state, void* data);
constexpr int32_t kObbErrorInternal = 20;    // AOBB_STATE_ERROR_INTERNAL
constexpr int32_t kObbErrorNotMounted = 23;  // AOBB_STATE_ERROR_NOT_MOUNTED
std::atomic<bool> g_said_obb{false};

// The platform reports from a binder thread; so does this, from its own.
void ReportObb(const char* filename, int32_t state, SysvObbCallback cb, void* data) {
  if (cb == nullptr) return;
  std::string name = filename != nullptr ? filename : "";
  std::thread([name, state, cb, data] {
    gesher::elf::SetupThreadTls();
    cb(name.c_str(), state, data);
  }).detach();
}

StorageManager* BIONIC_SYSV StorageManagerNew() { return new StorageManager(); }
void BIONIC_SYSV StorageManagerDelete(StorageManager* m) { delete m; }
void BIONIC_SYSV StorageManagerMountObb(StorageManager*, const char* filename, const char*,
                                        SysvObbCallback cb, void* data) {
  LogOnce(&g_said_obb, "AStorageManager_mountObb: OBB mounting is not supported");
  ReportObb(filename, kObbErrorInternal, cb, data);
}
void BIONIC_SYSV StorageManagerUnmountObb(StorageManager*, const char* filename, int,
                                          SysvObbCallback cb, void* data) {
  ReportObb(filename, kObbErrorNotMounted, cb, data);
}
int BIONIC_SYSV StorageManagerIsObbMounted(StorageManager*, const char*) { return 0; }
const char* BIONIC_SYSV StorageManagerGetMountedObbPath(StorageManager*, const char*) {
  return nullptr;
}

struct ObbInfo : public android::ObbFile {};

ObbInfo* BIONIC_SYSV ObbScannerGetObbInfo(const char* filename) {
  auto* info = new ObbInfo();
  if (!info->readFrom(filename)) {
    delete info;
    return nullptr;
  }
  info->incStrong(reinterpret_cast<void*>(&ObbScannerGetObbInfo));
  return info;
}
void BIONIC_SYSV ObbInfoDelete(ObbInfo* info) {
  if (info != nullptr) info->decStrong(reinterpret_cast<void*>(&ObbScannerGetObbInfo));
}
const char* BIONIC_SYSV ObbInfoGetPackageName(ObbInfo* info) {
  return info->getPackageName().c_str();
}
int32_t BIONIC_SYSV ObbInfoGetVersion(ObbInfo* info) { return info->getVersion(); }
int32_t BIONIC_SYSV ObbInfoGetFlags(ObbInfo* info) { return info->getFlags(); }

// --- ASharedMemory ---------------------------------------------------------------------------------

// libcutils' memfd regions (system/core/libcutils/ashmem-dev.cpp,
// memfd_create_region and memfd_set_prot_region), which ASharedMemory_* call:
// a sealable memfd whose size is fixed by F_SEAL_GROW | F_SEAL_SHRINK, made
// read-only for good by F_SEAL_FUTURE_WRITE. Chromium tells a memfd region by
// those seals; gesher-base stores and enforces them (memfd_seals.cc).
int BIONIC_SYSV SharedMemoryCreate(const char* name, size_t size) {
  if (size == 0) return errno = kEINVAL, -1;
  int fd = memfd_create(name != nullptr ? name : "none", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) return -1;
  if (gesher_ftruncate(fd, static_cast<off_t>(size)) != 0 ||
      fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) != 0) {
    const int saved = errno;
    close(fd);
    return errno = saved, -1;
  }
  return fd;
}
size_t BIONIC_SYSV SharedMemoryGetSize(int fd) {
  struct stat st {};
  if (fstat(fd, &st) != 0) return 0;
  return static_cast<size_t>(st.st_size);
}
int BIONIC_SYSV SharedMemorySetProt(int fd, int prot) {
  const int seals = fcntl(fd, F_GET_SEALS);
  if (seals == -1) return -1;
  if ((prot & PROT_WRITE) != 0) {
    // A region made read-only cannot become writable again (ashmem's EINVAL).
    if ((seals & F_SEAL_FUTURE_WRITE) != 0) return errno = kEINVAL, -1;
    return 0;
  }
  return fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) == 0 ? 0 : -1;
}

// --- ANativeWindow_fromSurface/toSurface ------------------------------------------------------
// The other ANativeWindow_* functions are in libandroid_window.cc. These two
// take a JNIEnv: the .so's is the bridge's proxy, and libandroid_runtime's
// functions (Microsoft ABI, in dalvikvm) want the runtime's real one. The
// Surface's native object is a hostgraphics Surface (a Win32Surface for a
// Gesher window); fromSurface takes a reference the .so releases.
ANativeWindow* BIONIC_SYSV WindowFromSurface(JNIEnv* env, jobject surface) {
  return ANativeWindow_fromSurface(RealJniEnv(env), surface);
}
jobject BIONIC_SYSV WindowToSurface(JNIEnv* env, ANativeWindow* window) {
  return ANativeWindow_toSurface(RealJniEnv(env), window);
}

// --- APerformanceHint: ADPF backend unavailable ------------------------------------------------
// Linux Bionic ENOTSUP == EOPNOTSUPP (95); pid_t on Android LP64 is 32-bit int32_t.

struct NdkWorkDuration {
  int64_t work_period_start_timestamp_nanos = -1;
  int64_t actual_total_duration_nanos = -1;
  int64_t actual_cpu_duration_nanos = -1;
  int64_t actual_gpu_duration_nanos = -1;
};

struct NdkSessionCreationConfig {
  std::vector<int32_t> tids;
  int64_t target_work_duration_nanos = 0;
  bool prefer_power_efficiency = false;
  bool graphics_pipeline = false;
  bool auto_cpu = false;
  bool auto_gpu = false;
};

APerformanceHintManager* BIONIC_SYSV PerfHintGetManager() { return nullptr; }
APerformanceHintSession* BIONIC_SYSV PerfHintCreateSession(APerformanceHintManager*, const int32_t*,
                                                           size_t, int64_t) {
  return nullptr;
}
int BIONIC_SYSV PerfHintCreateSessionUsingConfig(APerformanceHintManager* manager,
                                                 NdkSessionCreationConfig* config,
                                                 APerformanceHintSession** session_out) {
  if (session_out != nullptr) *session_out = nullptr;
  return (manager == nullptr || config == nullptr || session_out == nullptr) ? kEINVAL
                                                                             : kEOPNOTSUPP;
}
int64_t BIONIC_SYSV PerfHintGetPreferredUpdateRateNanos(APerformanceHintManager*) { return -1; }
int BIONIC_SYSV PerfHintGetMaxGraphicsPipelineThreadsCount(APerformanceHintManager*) { return 0; }
int BIONIC_SYSV PerfHintUpdateTargetWorkDuration(APerformanceHintSession* session,
                                                 int64_t target_duration_nanos) {
  return (session == nullptr || target_duration_nanos < 0) ? kEINVAL : kEOPNOTSUPP;
}
int BIONIC_SYSV PerfHintReportActualWorkDuration(APerformanceHintSession* session,
                                                 int64_t actual_duration_nanos) {
  return (session == nullptr || actual_duration_nanos <= 0) ? kEINVAL : kEOPNOTSUPP;
}
void BIONIC_SYSV PerfHintCloseSession(APerformanceHintSession*) {}
int BIONIC_SYSV PerfHintSetThreads(APerformanceHintSession* session, const int32_t* thread_ids,
                                   size_t size) {
  return (session == nullptr || thread_ids == nullptr || size == 0) ? kEINVAL : kEOPNOTSUPP;
}
int BIONIC_SYSV PerfHintSetPreferPowerEfficiency(APerformanceHintSession* session, bool) {
  return session == nullptr ? kEINVAL : kEOPNOTSUPP;
}
int BIONIC_SYSV PerfHintReportActualWorkDuration2(APerformanceHintSession* session,
                                                  NdkWorkDuration* work_duration) {
  return (session == nullptr || work_duration == nullptr) ? kEINVAL : kEOPNOTSUPP;
}
int BIONIC_SYSV PerfHintNotifyWorkloadIncrease(APerformanceHintSession* session, bool, bool,
                                               const char* identifier) {
  return (session == nullptr || identifier == nullptr) ? kEINVAL : kEOPNOTSUPP;
}
int BIONIC_SYSV PerfHintNotifyWorkloadReset(APerformanceHintSession* session, bool, bool,
                                            const char* identifier) {
  return (session == nullptr || identifier == nullptr) ? kEINVAL : kEOPNOTSUPP;
}
int BIONIC_SYSV PerfHintNotifyWorkloadSpike(APerformanceHintSession* session, bool, bool,
                                            const char* identifier) {
  return (session == nullptr || identifier == nullptr) ? kEINVAL : kEOPNOTSUPP;
}
APerformanceHintSession* BIONIC_SYSV PerfHintBorrowSessionFromJava(JNIEnv*, jobject) {
  return nullptr;
}
int BIONIC_SYSV PerfHintSetNativeSurfaces(APerformanceHintSession* session, ANativeWindow**, size_t,
                                          ASurfaceControl**, size_t) {
  return session == nullptr ? kEINVAL : kEOPNOTSUPP;
}
bool BIONIC_SYSV PerfHintIsFeatureSupported(int32_t) { return false; }

NdkWorkDuration* BIONIC_SYSV WorkDurationCreate() { return new NdkWorkDuration(); }
void BIONIC_SYSV WorkDurationRelease(NdkWorkDuration* wd) { delete wd; }
void BIONIC_SYSV WorkDurationSetWorkPeriodStartTimestampNanos(NdkWorkDuration* wd, int64_t v) {
  if (wd != nullptr) wd->work_period_start_timestamp_nanos = v;
}
void BIONIC_SYSV WorkDurationSetActualTotalDurationNanos(NdkWorkDuration* wd, int64_t v) {
  if (wd != nullptr) wd->actual_total_duration_nanos = v;
}
void BIONIC_SYSV WorkDurationSetActualCpuDurationNanos(NdkWorkDuration* wd, int64_t v) {
  if (wd != nullptr) wd->actual_cpu_duration_nanos = v;
}
void BIONIC_SYSV WorkDurationSetActualGpuDurationNanos(NdkWorkDuration* wd, int64_t v) {
  if (wd != nullptr) wd->actual_gpu_duration_nanos = v;
}

NdkSessionCreationConfig* BIONIC_SYSV SessionCreationConfigCreate() {
  return new NdkSessionCreationConfig();
}
void BIONIC_SYSV SessionCreationConfigRelease(NdkSessionCreationConfig* cfg) { delete cfg; }
void BIONIC_SYSV SessionCreationConfigSetTids(NdkSessionCreationConfig* cfg, const int32_t* tids,
                                              size_t size) {
  if (cfg != nullptr && tids != nullptr && size > 0) cfg->tids.assign(tids, tids + size);
}
void BIONIC_SYSV SessionCreationConfigSetTargetWorkDurationNanos(NdkSessionCreationConfig* cfg,
                                                                 int64_t v) {
  if (cfg != nullptr) cfg->target_work_duration_nanos = v;
}
void BIONIC_SYSV SessionCreationConfigSetPreferPowerEfficiency(NdkSessionCreationConfig* cfg,
                                                                bool enabled) {
  if (cfg != nullptr) cfg->prefer_power_efficiency = enabled;
}
void BIONIC_SYSV SessionCreationConfigSetGraphicsPipeline(NdkSessionCreationConfig* cfg,
                                                          bool enabled) {
  if (cfg != nullptr) cfg->graphics_pipeline = enabled;
}
void BIONIC_SYSV SessionCreationConfigSetNativeSurfaces(NdkSessionCreationConfig*, ANativeWindow**,
                                                        size_t, ASurfaceControl**, size_t) {}
void BIONIC_SYSV SessionCreationConfigSetUseAutoTiming(NdkSessionCreationConfig* cfg, bool cpu,
                                                       bool gpu) {
  if (cfg != nullptr) {
    cfg->auto_cpu = cpu;
    cfg->auto_gpu = gpu;
  }
}

// ASurfaceControl_fromJava (API 34): the layer standing for a Java
// SurfaceControl, by its native object (surface_control.cc keeps the layers;
// ADR 0089). As on Android, a null or released SurfaceControl is fatal.
ASurfaceControl* BIONIC_SYSV SurfaceControlFromJava(JNIEnv* env, jobject surface_control) {
  JNIEnv* real = RealJniEnv(env);
  if (surface_control == nullptr) {
    std::fprintf(stderr, "gesher libandroid: ASurfaceControl_fromJava: null SurfaceControl\n");
    std::abort();
  }
  jclass c = real->FindClass("android/view/SurfaceControl");
  jfieldID native_field = c != nullptr ? real->GetFieldID(c, "mNativeObject", "J") : nullptr;
  jfieldID name_field = c != nullptr ? real->GetFieldID(c, "mName", "Ljava/lang/String;") : nullptr;
  if (real->ExceptionCheck()) real->ExceptionClear();
  const jlong native_object = native_field != nullptr ? real->GetLongField(surface_control, native_field) : 0;
  if (native_object == 0) {
    std::fprintf(stderr, "gesher libandroid: ASurfaceControl_fromJava: the SurfaceControl is not valid\n");
    std::abort();
  }
  std::string name = "java";
  if (name_field != nullptr) {
    if (auto s = static_cast<jstring>(real->GetObjectField(surface_control, name_field))) {
      if (const char* utf = real->GetStringUTFChars(s, nullptr)) {
        name = utf;
        real->ReleaseStringUTFChars(s, utf);
      }
      real->DeleteLocalRef(s);
    }
  }
  if (c != nullptr) real->DeleteLocalRef(c);
  return sc::ForJavaSurfaceControl(native_object, name.c_str());
}

// --- the table ---------------------------------------------------------------------------------------

void Register() {
  struct Entry {
    const char* name;
    void* fn;
  };
#define E(name, fn) {name, reinterpret_cast<void*>(&fn)}
#define CFG(Name) E("AConfiguration_get" #Name, ConfigGet##Name), E("AConfiguration_set" #Name, ConfigSet##Name)
  static const Entry kEntries[] = {
      // Assets.
      E("AAssetManager_fromJava", AssetManagerFromJava),
      E("AAssetManager_open", AssetManagerOpen),
      E("AAssetManager_openDir", AssetManagerOpenDir),
      E("AAssetDir_getNextFileName", AssetDirGetNextFileName),
      E("AAssetDir_rewind", AssetDirRewind),
      E("AAssetDir_close", AssetDirClose),
      E("AAsset_read", AssetRead),
      E("AAsset_seek", AssetSeek),
      E("AAsset_seek64", AssetSeek),
      E("AAsset_close", AssetClose),
      E("AAsset_getBuffer", AssetGetBuffer),
      E("AAsset_getLength", AssetGetLength),
      E("AAsset_getLength64", AssetGetLength),
      E("AAsset_getRemainingLength", AssetGetRemainingLength),
      E("AAsset_getRemainingLength64", AssetGetRemainingLength),
      E("AAsset_openFileDescriptor", AssetOpenFileDescriptor),
      E("AAsset_openFileDescriptor64", AssetOpenFileDescriptor),
      E("AAsset_isAllocated", AssetIsAllocated),
      // Configuration.
      E("AConfiguration_new", ConfigurationNew),
      E("AConfiguration_delete", ConfigurationDelete),
      E("AConfiguration_fromAssetManager", ConfigurationFromAssetManager),
      E("AConfiguration_copy", ConfigurationCopy),
      E("AConfiguration_diff", ConfigurationDiff),
      E("AConfiguration_match", ConfigurationMatch),
      E("AConfiguration_isBetterThan", ConfigurationIsBetterThan),
      CFG(Mcc), CFG(Mnc), CFG(Orientation), CFG(Touchscreen), CFG(Density), CFG(Keyboard),
      CFG(Navigation), CFG(SdkVersion), CFG(ScreenWidthDp), CFG(ScreenHeightDp),
      CFG(SmallestScreenWidthDp), CFG(KeysHidden), CFG(NavHidden), CFG(ScreenSize),
      CFG(ScreenLong), CFG(LayoutDirection), CFG(ScreenRound), CFG(UiModeType),
      CFG(UiModeNight), CFG(Language), CFG(Country),
      // Looper.
      E("ALooper_forThread", LooperForThread),
      E("ALooper_prepare", LooperPrepare),
      E("ALooper_acquire", LooperAcquire),
      E("ALooper_release", LooperRelease),
      E("ALooper_pollOnce", LooperPollOnce),
      E("ALooper_pollAll", LooperPollAll),
      E("ALooper_wake", LooperWake),
      E("ALooper_addFd", LooperAddFd),
      E("ALooper_removeFd", LooperRemoveFd),
      // Tracing.
      E("ATrace_isEnabled", TraceIsEnabled),
      E("ATrace_beginSection", TraceBeginSection),
      E("ATrace_endSection", TraceEndSection),
      E("ATrace_beginAsyncSection", TraceAsyncSection),
      E("ATrace_endAsyncSection", TraceAsyncSection),
      E("ATrace_setCounter", TraceSetCounter),
      // Storage and OBB files.
      E("AStorageManager_new", StorageManagerNew),
      E("AStorageManager_delete", StorageManagerDelete),
      E("AStorageManager_mountObb", StorageManagerMountObb),
      E("AStorageManager_unmountObb", StorageManagerUnmountObb),
      E("AStorageManager_isObbMounted", StorageManagerIsObbMounted),
      E("AStorageManager_getMountedObbPath", StorageManagerGetMountedObbPath),
      E("AObbScanner_getObbInfo", ObbScannerGetObbInfo),
      E("AObbInfo_delete", ObbInfoDelete),
      E("AObbInfo_getPackageName", ObbInfoGetPackageName),
      E("AObbInfo_getVersion", ObbInfoGetVersion),
      E("AObbInfo_getFlags", ObbInfoGetFlags),
      // Shared memory.
      E("ASharedMemory_create", SharedMemoryCreate),
      E("ASharedMemory_getSize", SharedMemoryGetSize),
      E("ASharedMemory_setProt", SharedMemorySetProt),
      // Surfaces (the rest of ANativeWindow_*: libandroid_window.cc).
      E("ANativeWindow_fromSurface", WindowFromSurface),
      E("ANativeWindow_toSurface", WindowToSurface),
      // Performance hints (ADPF): unsupported, manager queries return null.
      E("APerformanceHint_getManager", PerfHintGetManager),
      E("APerformanceHint_createSession", PerfHintCreateSession),
      E("APerformanceHint_createSessionUsingConfig", PerfHintCreateSessionUsingConfig),
      E("APerformanceHint_getPreferredUpdateRateNanos", PerfHintGetPreferredUpdateRateNanos),
      E("APerformanceHint_getMaxGraphicsPipelineThreadsCount",
        PerfHintGetMaxGraphicsPipelineThreadsCount),
      E("APerformanceHint_updateTargetWorkDuration", PerfHintUpdateTargetWorkDuration),
      E("APerformanceHint_reportActualWorkDuration", PerfHintReportActualWorkDuration),
      E("APerformanceHint_closeSession", PerfHintCloseSession),
      E("APerformanceHint_setThreads", PerfHintSetThreads),
      E("APerformanceHint_setPreferPowerEfficiency", PerfHintSetPreferPowerEfficiency),
      E("APerformanceHint_reportActualWorkDuration2", PerfHintReportActualWorkDuration2),
      E("APerformanceHint_notifyWorkloadIncrease", PerfHintNotifyWorkloadIncrease),
      E("APerformanceHint_notifyWorkloadReset", PerfHintNotifyWorkloadReset),
      E("APerformanceHint_notifyWorkloadSpike", PerfHintNotifyWorkloadSpike),
      E("APerformanceHint_borrowSessionFromJava", PerfHintBorrowSessionFromJava),
      E("APerformanceHint_setNativeSurfaces", PerfHintSetNativeSurfaces),
      E("APerformanceHint_isFeatureSupported", PerfHintIsFeatureSupported),
      E("AWorkDuration_create", WorkDurationCreate),
      E("AWorkDuration_release", WorkDurationRelease),
      E("AWorkDuration_setWorkPeriodStartTimestampNanos",
        WorkDurationSetWorkPeriodStartTimestampNanos),
      E("AWorkDuration_setActualTotalDurationNanos", WorkDurationSetActualTotalDurationNanos),
      E("AWorkDuration_setActualCpuDurationNanos", WorkDurationSetActualCpuDurationNanos),
      E("AWorkDuration_setActualGpuDurationNanos", WorkDurationSetActualGpuDurationNanos),
      E("ASessionCreationConfig_create", SessionCreationConfigCreate),
      E("ASessionCreationConfig_release", SessionCreationConfigRelease),
      E("ASessionCreationConfig_setTids", SessionCreationConfigSetTids),
      E("ASessionCreationConfig_setTargetWorkDurationNanos",
        SessionCreationConfigSetTargetWorkDurationNanos),
      E("ASessionCreationConfig_setPreferPowerEfficiency",
        SessionCreationConfigSetPreferPowerEfficiency),
      E("ASessionCreationConfig_setGraphicsPipeline", SessionCreationConfigSetGraphicsPipeline),
      E("ASessionCreationConfig_setNativeSurfaces", SessionCreationConfigSetNativeSurfaces),
      E("ASessionCreationConfig_setUseAutoTiming", SessionCreationConfigSetUseAutoTiming),
      // The rest of ASurfaceControl_*: surface_control.cc.
      E("ASurfaceControl_fromJava", SurfaceControlFromJava),
      // ANativeActivity_*: native_activity.cc.
  };
#undef CFG
#undef E
  for (const Entry& e : kEntries) AddBionicSymbol(e.name, e.fn);
  RegisterNdkSensors();
  // __system_property_* read and write the runtime's properties (what
  // gesher-app loaded from build.prop), as an app's code sees them on a
  // device (extra_bionic.cc).
  SetPropertyAccessors(
      [](const char* name, std::string* value) {
        *value = android::base::GetProperty(name, "");
        return !value->empty();
      },
      [](const char* name, const char* value) { return android::base::SetProperty(name, value); });
}

[[maybe_unused]] const bool g_registered = (Register(), true);

}  // namespace

}  // namespace gesher::bionic
