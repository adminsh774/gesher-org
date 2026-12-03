// Gesher: the audio state shared by a device's processes (shared_state.h).

#include "shared_state.h"

#include "platform.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <string>

#include "engine.h"
#include "log.h"

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#include <sys/types.h>
#endif
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
// The Win32 interlocked operations, as the compiler's atomics (Darwin).
namespace {
using LONG = int32_t;
using LONG64 = int64_t;
inline LONG InterlockedIncrement(volatile LONG* p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
inline LONG64 InterlockedCompareExchange64(volatile LONG64* p, LONG64 exchange, LONG64 expected) {
  __atomic_compare_exchange_n(p, &expected, exchange, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return expected;
}
inline void MemoryBarrier() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
}  // namespace
#endif

namespace gesher::media {

struct SharedAudioState {
  uint32_t magic;
  uint32_t version;
  volatile LONG generation;
  volatile LONG next_session;
  volatile LONG lock;  // the updates' spin lock, taken inside the named mutex (Windows)
  // Darwin's spin lock: its owner's start time (microseconds, 44 bits) over its pid
  // (20 bits), so a pid reused by another process is told from the owner. 0 = free.
  volatile LONG64 lock_owner;
  int32_t index[kNumStreamTypes];
  int32_t min_index[kNumStreamTypes];
  int32_t max_index[kNumStreamTypes];
  int32_t muted[kNumStreamTypes];
  volatile LONG64 active_until_ms[kNumStreamTypes];
  float master_volume;
  int32_t master_mute;
  float capture_volume;  // slice 4: the input gain applied to every recorder
  int32_t capture_mute;  // slice 4: AudioManager.setMicrophoneMute
};

namespace {

constexpr uint32_t kMagic = 0x47415544;  // 'GAUD'
constexpr uint32_t kVersion = 3;  // 2: lock_owner added (Darwin); 3: capture_volume, capture_mute

// AudioService's default maximum indexes (MAX_STREAM_VOLUME) and minimums
// (MIN_STREAM_VOLUME), by stream type.
constexpr int kMaxIndex[kNumStreamTypes] = {5, 7, 7, 15, 7, 7, 15, 7, 15, 15, 15, 15};
constexpr int kMinIndex[kNumStreamTypes] = {1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};

#ifdef _WIN32
// A device's name for its Windows objects: ANDROID_DATA's Java hashCode, as
// com.gesher.server.Device names its mutex (here over the variable itself).
std::wstring MappingName() {
  const wchar_t* data = _wgetenv(L"ANDROID_DATA");
  std::wstring d = data != nullptr && *data != 0 ? data : L"/data";
  int32_t h = 0;
  for (wchar_t c : d) {
    wchar_t l = static_cast<wchar_t>(std::towlower(c == L'\\' ? L'/' : c));
    h = static_cast<int32_t>(31u * static_cast<uint32_t>(h) + static_cast<uint32_t>(l));
  }
  wchar_t buf[64];
  swprintf(buf, 64, L"Local\\gesher-%08x-audio", static_cast<uint32_t>(h));
  return buf;
}

#endif

void InitDefaults(SharedAudioState* s) {
  memset(s, 0, sizeof(*s));
  s->version = kVersion;
  s->next_session = 1;
  for (int i = 0; i < kNumStreamTypes; i++) {
    s->min_index[i] = kMinIndex[i];
    s->max_index[i] = kMaxIndex[i];
    // A Windows app's sessions start at full volume; so do Gesher's streams.
    s->index[i] = kMaxIndex[i];
  }
  s->master_volume = 1.0f;
  s->capture_volume = 1.0f;
  MemoryBarrier();
  s->magic = kMagic;
}

#ifdef _WIN32
SharedAudioState* OpenSharedAudioState() {
  std::wstring name = MappingName();
  HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                sizeof(SharedAudioState), name.c_str());
  bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
  void* view = h != nullptr ? MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedAudioState))
                            : nullptr;
  if (view == nullptr) {
    MEDIA_LOGW("audio state: no shared mapping (error %lu); volumes are this process's",
               GetLastError());
    auto* s = new SharedAudioState;
    InitDefaults(s);
    return s;
  }
  // The handle stays open for the process's life: the mapping lives as long
  // as some process of the device has it.
  auto* s = static_cast<SharedAudioState*>(view);
  if (!existed) {
    InitDefaults(s);
  } else {
    // Another process is initializing it: wait for its magic.
    for (int i = 0; i < 1000 && s->magic != kMagic; i++) Sleep(1);
    if (s->magic != kMagic || s->version != kVersion) InitDefaults(s);
  }
  return s;
}

// The device's lock for the multi-field updates: a named mutex beside the
// mapping, then the mapping's spin lock inside it. A process stopped by a
// tracer (ptrace, ADR 0093) is stopped only outside Gesher's cross-process
// mutexes ("gesher..." names), so it never holds the spin lock while
// stopped: the mutex is taken first and the spin lock is only held inside
// it. The spin lock still excludes a process that could not take the mutex
// (it could not create it, or an older binary that only spins): every user
// takes it.
HANDLE LockMutex() {
  static HANDLE mutex = CreateMutexW(nullptr, FALSE, (MappingName() + L"-lock").c_str());
  return mutex;
}

class SpinLock {
 public:
  explicit SpinLock(SharedAudioState* s) : s_(s), mutex_(LockMutex()) {
    if (mutex_ != nullptr) {
      const DWORD wait = WaitForSingleObject(mutex_, INFINITE);
      // A holder that died inside the mutex may have left the spin lock
      // taken; with the mutex, no one else holds it.
      if (wait == WAIT_ABANDONED) InterlockedExchange(&s_->lock, 0);
      if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) mutex_ = nullptr;
    }
    for (int spins = 0; InterlockedCompareExchange(&s_->lock, 1, 0) != 0; spins++) {
      if (spins > 64) Sleep(0);
    }
  }
  ~SpinLock() {
    InterlockedExchange(&s_->lock, 0);
    if (mutex_ != nullptr) ReleaseMutex(mutex_);
  }

 private:
  SharedAudioState* s_;
  HANDLE mutex_;
};
#else
// Darwin: a POSIX shared memory object named from ANDROID_DATA, as the Windows
// mapping is: every process of a device (the system server's AudioService
// writes the volumes, each app's Engine reads them) opens the same state.
//
// The name is "/gesher-<hash>-audio" (20 characters; macOS limits shm names to
// 31): <hash> is ANDROID_DATA's Java hashCode, lowercased, as the Windows name.
// The first process creates the object (O_EXCL), sizes it and initializes it;
// the others wait for its size and magic. macOS removes a shm object only at
// shm_unlink or reboot, so the object outlives the device's processes: the
// stream volumes persist until reboot (harmless, 4 KiB) and a stale lock is
// recovered below.
std::string ObjectName() {
  const char* data = getenv("ANDROID_DATA");
  std::string d = data != nullptr && *data != 0 ? data : "/data";
  int32_t h = 0;
  for (char c : d) {
    int l = tolower(static_cast<unsigned char>(c));
    h = static_cast<int32_t>(31u * static_cast<uint32_t>(h) + static_cast<uint32_t>(l));
  }
  char buf[32];
  snprintf(buf, sizeof(buf), "/gesher-%08x-audio", static_cast<uint32_t>(h));
  return buf;
}

SharedAudioState* LocalState(const char* why) {
  MEDIA_LOGW("audio state: no shared memory (%s); volumes are this process's", why);
  auto* s = new SharedAudioState;
  InitDefaults(s);
  return s;
}

// One attempt at the shared object. Returns the mapping, nullptr with *retry
// set when the object was stale (never sized by a dead creator, or of an older
// layout) and has been unlinked, or a process-local state on a hard failure.
SharedAudioState* OpenOnce(const std::string& name, bool* retry) {
  *retry = false;
  bool created = true;
  int fd = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
  if (fd < 0 && errno == EEXIST) {
    created = false;
    fd = shm_open(name.c_str(), O_RDWR, 0600);
    if (fd < 0 && errno == ENOENT) {  // unlinked since: try again
      *retry = true;
      return nullptr;
    }
  }
  if (fd < 0) return LocalState(strerror(errno));
  if (created) {
    // Only the creator sizes it (macOS refuses a second ftruncate).
    if (ftruncate(fd, sizeof(SharedAudioState)) != 0) {
      const int err = errno;
      close(fd);
      shm_unlink(name.c_str());
      return LocalState(strerror(err));
    }
  } else {
    // The creator may not have sized it yet.
    struct stat st;
    bool sized = false;
    for (int i = 0; i < 1000 && !sized; i++) {
      sized = fstat(fd, &st) == 0 && static_cast<size_t>(st.st_size) >= sizeof(SharedAudioState);
      if (!sized) usleep(1000);
    }
    if (!sized) {
      // A creator that died between shm_open(O_EXCL) and ftruncate (or an
      // object of an older, smaller layout) wedges every joiner: remove it so
      // the next attempt creates it afresh. Only an object still not the right
      // size is removed (re-checked just before), so a creator that has since
      // sized it is not undone.
      const bool still = fstat(fd, &st) == 0 && static_cast<size_t>(st.st_size) < sizeof(SharedAudioState);
      close(fd);
      if (!still) {
        *retry = true;
        return nullptr;
      }
      MEDIA_LOGW("audio state: removing an unsized shared object (its creator died?)");
      shm_unlink(name.c_str());
      *retry = true;
      return nullptr;
    }
  }
  void* view = mmap(nullptr, sizeof(SharedAudioState), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  const int err = errno;
  close(fd);  // the mapping keeps the object
  if (view == MAP_FAILED) return LocalState(strerror(err));
  auto* s = static_cast<SharedAudioState*>(view);
  if (created) {
    InitDefaults(s);
  } else {
    // Another process is initializing it: wait for its magic. A stale object
    // of another version is re-initialized, as on Windows.
    for (int i = 0; i < 1000 && s->magic != kMagic; i++) usleep(1000);
    if (s->magic != kMagic || s->version != kVersion) InitDefaults(s);
  }
  return s;
}

SharedAudioState* OpenSharedAudioState() {
  const std::string name = ObjectName();
  for (int attempt = 0; attempt < 4; attempt++) {
    bool retry = false;
    SharedAudioState* s = OpenOnce(name, &retry);
    if (s != nullptr) return s;
    if (!retry) break;
    usleep(static_cast<useconds_t>(1000 * (1 + attempt * 5)));
  }
  return LocalState("the shared object could not be created or repaired");
}

// The identity of a process: start time (microseconds, 44 bits) over pid (20
// bits; macOS pids stay below 100000). Alive is false for a process that is gone
// or a zombie. sysctl(KERN_PROC_PID) works whatever the process's owner, where
// kill(pid, 0) answers EPERM for another user's process.
struct Proc {
  bool alive;
  LONG64 id;
};

Proc ProcOf(pid_t pid) {
#ifdef __APPLE__
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
  struct kinfo_proc kp;
  size_t len = sizeof(kp);
  memset(&kp, 0, sizeof(kp));
  if (sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len < sizeof(kp) || kp.kp_proc.p_pid != pid) {
    return {false, 0};
  }
  const uint64_t start = static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_sec) * 1000000u +
                         static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_usec);
  return {kp.kp_proc.p_stat != SZOMB,
          static_cast<LONG64>(((start & 0xFFFFFFFFFFFull) << 20) | (static_cast<uint64_t>(pid) & 0xFFFFF))};
#else
  // Other POSIX hosts (the Linux test runs): no start time; pid liveness only.
  const bool alive = kill(pid, 0) == 0 || errno == EPERM;
  return {alive, static_cast<LONG64>(pid) & 0xFFFFF};
#endif
}

// The updates' spin lock holds its owner's identity (start time and pid), so a
// lock left by a process that died inside it (there is no abandoned-mutex
// signal here) is taken over once its owner is provably gone: no such process,
// a zombie, or a pid now belonging to a process that started later. A live
// owner is waited for, but only for a bounded time: when takeover cannot be
// proven safe by then the lock is skipped (loudly, once), as a process-local
// fallback, rather than wedging the caller; the updates are single stores.
class SpinLock {
 public:
  explicit SpinLock(SharedAudioState* s) : s_(s) {
    static const LONG64 me = ProcOf(getpid()).id;
    me_ = me;
    const auto begin = std::chrono::steady_clock::now();
    for (int spins = 0;; spins++) {
      if (InterlockedCompareExchange64(&s_->lock_owner, me_, 0) == 0) {
        held_ = true;
        return;
      }
      if (spins > 64) sched_yield();
      if (spins > 0 && spins % 2000 == 0) {
        const LONG64 owner = s_->lock_owner;
        if (owner != 0 && OwnerGone(owner) &&
            InterlockedCompareExchange64(&s_->lock_owner, me_, owner) == owner) {
          held_ = true;
          return;
        }
        if (std::chrono::steady_clock::now() - begin > std::chrono::seconds(2)) {
          static bool warned = false;
          if (!warned) {
            warned = true;
            MEDIA_LOGW("audio state: lock held by pid %d for over 2s and not provably dead; "
                       "updating without it", static_cast<int>(owner & 0xFFFFF));
          }
          return;  // held_ stays false
        }
      }
    }
  }
  ~SpinLock() {
    // Release only a lock this process still owns (a takeover by another
    // process after a skipped wait must not be undone).
    if (held_) InterlockedCompareExchange64(&s_->lock_owner, 0, me_);
  }

 private:
  static bool OwnerGone(LONG64 owner) {
    const pid_t pid = static_cast<pid_t>(owner & 0xFFFFF);
    const Proc p = ProcOf(pid);
    if (!p.alive) return true;
#ifdef __APPLE__
    return p.id != owner;  // the pid is reused by a process that started later
#else
    return false;
#endif
  }

  SharedAudioState* s_;
  LONG64 me_ = 0;
  bool held_ = false;
};
#endif

bool Valid(int stream) { return stream >= 0 && stream < kNumStreamTypes; }

void Bump(SharedAudioState* s) { InterlockedIncrement(&s->generation); }

}  // namespace

SharedAudioState* State() {
  static SharedAudioState* state = OpenSharedAudioState();
  return state;
}

void InitStreamVolume(int stream, int min_index, int max_index) {
  if (!Valid(stream) || max_index <= min_index) return;
  SharedAudioState* s = State();
  {
    SpinLock lock(s);
    int old_max = s->max_index[stream];
    if (old_max == max_index && s->min_index[stream] == min_index) return;
    // Keep the level: an index at the old maximum stays at the new one.
    int idx = old_max > 0 ? static_cast<int>(std::lround(
                                static_cast<double>(s->index[stream]) * max_index / old_max))
                          : max_index;
    s->min_index[stream] = min_index;
    s->max_index[stream] = max_index;
    s->index[stream] = std::clamp(idx, min_index, max_index);
  }
  Bump(s);
}

void SetStreamVolume(int stream, int index, bool muted) {
  if (!Valid(stream)) return;
  SharedAudioState* s = State();
  {
    SpinLock lock(s);
    s->index[stream] = std::clamp(index, s->min_index[stream], s->max_index[stream]);
    s->muted[stream] = muted ? 1 : 0;
  }
  Bump(s);
}

int GetStreamVolume(int stream) { return Valid(stream) ? State()->index[stream] : 0; }
int GetStreamMinVolume(int stream) { return Valid(stream) ? State()->min_index[stream] : 0; }
int GetStreamMaxVolume(int stream) { return Valid(stream) ? State()->max_index[stream] : 0; }
bool GetStreamMuted(int stream) { return Valid(stream) && State()->muted[stream] != 0; }

float StreamGain(int stream) {
  if (!Valid(stream)) return 1.0f;
  SharedAudioState* s = State();
  int a = StreamAlias(stream);
  if (s->muted[a] != 0 || s->muted[stream] != 0) return 0.0f;
  int max = s->max_index[a];
  if (max <= 0) return 1.0f;
  return std::clamp(static_cast<float>(s->index[a]) / static_cast<float>(max), 0.0f, 1.0f);
}

void SetStreamGainFromSession(int stream, float level, bool muted) {
  if (!Valid(stream)) return;
  SharedAudioState* s = State();
  int a = StreamAlias(stream);
  bool changed = false;
  {
    SpinLock lock(s);
    for (int i = 0; i < kNumStreamTypes; i++) {
      if (StreamAlias(i) != a) continue;
      // lround(NaN) is undefined: NaN is silence, +/-inf clamps with the rest.
      const float safe_level = std::isnan(level) ? 0.0f : std::clamp(level, 0.0f, 1.0f);
      int idx = std::clamp(static_cast<int>(std::lround(safe_level * s->max_index[i])),
                           s->min_index[i], s->max_index[i]);
      int m = muted ? 1 : 0;
      if (s->index[i] != idx || s->muted[i] != m) changed = true;
      s->index[i] = idx;
      s->muted[i] = m;
    }
  }
  if (changed) Bump(s);
}

void SetMasterVolume(float v) {
  // NaN is silence, never a poisoned sample (clamp passes NaN through).
  State()->master_volume = std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 1.0f);
  Bump(State());
}
float GetMasterVolume() { return State()->master_volume; }
void SetMasterMute(bool mute) {
  State()->master_mute = mute ? 1 : 0;
  Bump(State());
}
bool GetMasterMute() { return State()->master_mute != 0; }

void SetCaptureVolume(float v) {
  // NaN would poison every recorder's samples: treat it as full scale's opposite, silence.
  State()->capture_volume = std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 1.0f);
  Bump(State());
}
float GetCaptureVolume() { return State()->capture_volume; }
void SetCaptureMute(bool mute) {
  State()->capture_mute = mute ? 1 : 0;
  Bump(State());
}
bool GetCaptureMute() { return State()->capture_mute != 0; }

float OutputGain() {
  SharedAudioState* s = State();
  return s->master_mute != 0 ? 0.0f : s->master_volume;
}
float CaptureGain() {
  SharedAudioState* s = State();
  return s->capture_mute != 0 ? 0.0f : s->capture_volume;
}

uint32_t Generation() { return static_cast<uint32_t>(State()->generation); }

void MarkStreamActive(int stream, uint64_t until_ms) {
  if (!Valid(stream)) return;
  SharedAudioState* s = State();
  LONG64 old = s->active_until_ms[stream];
  while (static_cast<uint64_t>(old) < until_ms) {
    LONG64 prev = InterlockedCompareExchange64(&s->active_until_ms[stream],
                                               static_cast<LONG64>(until_ms), old);
    if (prev == old) break;
    old = prev;
  }
}

bool StreamActive(int stream, int in_past_ms) {
  if (!Valid(stream)) return false;
  uint64_t until = static_cast<uint64_t>(State()->active_until_ms[stream]);
  return until + static_cast<uint64_t>(std::max(in_past_ms, 0)) >= TickMs();
}

int NewSessionId() {
  // As AudioFlinger's unique ids: a counter in steps of AUDIO_UNIQUE_ID_USE_MAX
  // (8) with the use in the low bits (AUDIO_UNIQUE_ID_USE_SESSION = 1).
  LONG n = InterlockedIncrement(&State()->next_session);
  return static_cast<int>((n << 3) | 1);
}

}  // namespace gesher::media
