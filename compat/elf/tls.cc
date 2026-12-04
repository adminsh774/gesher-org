// gesher ELF loader: thread-local storage (tls.h).

#include "tls.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef __APPLE__
extern "C" int pthread_threadid_np(pthread_t, uint64_t*);
#elif defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
// The fork set (gesher/fork.h); a host test that compiles this file alone
// supplies a stub of it, or none.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

namespace gesher::elf {

namespace {

// bionic's x86-64 TCB slots (bionic/libc/platform/bionic/tls_defines.h).
constexpr size_t kSlotSelf = 0;        // %fs:0   = the thread pointer itself
constexpr size_t kSlotStackGuard = 5;  // %fs:0x28 = the stack-protector cookie
constexpr size_t kPage = 0x1000;
// Address space reserved below each thread pointer for static TLS; pages are
// committed as modules are assigned. Modules beyond it are dynamic-only.
constexpr size_t kStaticReserve = 1 << 20;
// The TCB page above the thread pointer.
constexpr size_t kTcbReserve = 0x10000;

#ifdef _WIN32
// TEB64.TlsSlots: 64 inline slots; higher indices are not reachable with one
// %gs-relative load (the same constraint as ART's thread register, ADR 0006).
constexpr uint32_t kTebTlsSlots = 0x1480;
constexpr DWORD kInlineTlsSlots = 64;
#endif

size_t AlignUp(size_t v, size_t a) { return a <= 1 ? v : (v + a - 1) & ~(a - 1); }

// The host page size: commit granularity for the arena (the guest layout
// arithmetic stays in 4 KiB units; committing whole host pages is fine).
size_t HostPage() {
#ifdef _WIN32
  return kPage;
#else
  static const size_t size = [] {
    long v = sysconf(_SC_PAGESIZE);
    return v > 0 ? static_cast<size_t>(v) : kPage;
  }();
  return size;
#endif
}

// A stable per-thread identity for module ownership.
uint64_t ThreadKey() {
#ifdef _WIN32
  return GetCurrentThreadId();
#elif defined(__APPLE__)
  uint64_t id = 0;
  pthread_threadid_np(pthread_self(), &id);
  return id;
#else
  return static_cast<uint64_t>(syscall(SYS_gettid));
#endif
}

void* AlignedAlloc(size_t size, size_t align) {
#ifdef _WIN32
  return _aligned_malloc(size, align);
#else
  void* p = nullptr;
  return posix_memalign(&p, align, size) == 0 ? p : nullptr;
#endif
}

void AlignedFree(void* p) {
#ifdef _WIN32
  _aligned_free(p);
#else
  free(p);
#endif
}

// One thread's block.
struct Arena {
  uint8_t* reservation = nullptr;
  uintptr_t tp = 0;
  size_t committed = 0;              // bytes committed below tp
  // Provisional entries are guarded by g_mutex because rollback visits every
  // arena. A published entry moves to the thread-owned cache on its next use.
  std::unordered_map<size_t, uint8_t*> module_base;
  // Only the owning thread reads or writes this cache. Published modules cannot
  // be rolled back and their IDs are never reused, so no registry lock is
  // needed on an already cached access. Future successful-unload support must
  // establish its own invalidation contract before retiring these addresses.
  std::unordered_map<size_t, uint8_t*> published_base;
  std::vector<void*> dynamic;         // dynamic copies to free
  Arena* retired_next = nullptr;      // in g_retired_arenas
};

struct ModuleRecord {
  TlsModule* module;
  uint64_t owner_thread;  // only this thread may use or discard an unpublished module
  bool prepared = false;  // relocated image is usable by the owner before graph publication
};

std::mutex g_mutex;                 // guards everything below
size_t g_static_size = 0;           // highest live extent below TP
size_t g_next_module_id = 1;
std::unordered_map<size_t, ModuleRecord> g_modules;  // only live assigned modules
std::vector<Arena*> g_arenas;       // every live thread's block

#ifdef _WIN32
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
DWORD g_slot_index = TLS_OUT_OF_INDEXES;
uint32_t g_slot_offset = 0;
DWORD g_fls = FLS_OUT_OF_INDEXES;  // per-thread Arena*, freed at thread exit
#else
pthread_once_t g_once = PTHREAD_ONCE_INIT;
pthread_key_t g_arena_key = 0;
// Guest-set thread pointer override (__set_tls / rewritten msr sites):
// nonzero wins over the loader arena's TP in GesherThreadBlock.
pthread_key_t g_tp_override_key = 0;
pthread_key_t g_tp_override_set_key = 0;  // distinguishes TP=0 from no override
bool g_slots_ready = false;
#endif

void FreeArena(Arena* a) {
  for (void* p : a->dynamic) AlignedFree(p);
#ifdef _WIN32
  VirtualFree(a->reservation, 0, MEM_RELEASE);
#else
  munmap(a->reservation, kStaticReserve + kTcbReserve);
#endif
  delete a;
}

// Arenas of threads that left while a fork held g_mutex: freed by the next
// thread that takes it (a lock-free list; the FLS callback runs under ntdll's
// loader lock, which the fork's clone waits for, so it must not wait).
std::atomic<Arena*> g_retired_arenas{nullptr};

#ifndef _WIN32
// The arena this thread is building right now (set once its pages are
// committed and its TCB written, before the static images are copied).
// A signal delivered during the build whose handler runs guest code
// reaches GesherThreadBlock with no arena published yet; returning the
// building arena's TP (committed, zero-filled) is safe, while taking
// g_mutex again would deadlock against the interrupted build.
thread_local Arena* g_building_arena = nullptr;
// Set when this thread's arena destructor runs. Guest code in later
// pthread-key destructor passes that touches TLS must not rebuild a
// per-thread arena: POSIX stops calling destructors after
// PTHREAD_DESTRUCTOR_ITERATIONS passes, so a rebuilt arena could leak.
// An exiting thread gets its OWN fallback arena instead (built once per
// thread, kept in g_arenas so module publication keeps its images current,
// never freed: a small leak on this re-entrant exit path). One arena per
// exiting thread, never shared, so concurrent destructors on different
// threads never write the same TLS storage.
thread_local bool g_thread_exiting = false;
thread_local Arena* t_fallback_arena = nullptr;
#endif

// keep_stash: leave g_building_arena set on return (the caller clears it
// once the arena is published, see TlsSetupThread). Whatever the value,
// every other exit clears it, so a failed build cannot leave a stale stash.
Arena* BuildArenaLocked(bool keep_stash);  // defined below; the arena destructor builds the fallback

// Under g_mutex.
void RemoveArenaLocked(Arena* a) {
  for (size_t i = 0; i < g_arenas.size(); ++i) {
    if (g_arenas[i] == a) {
      g_arenas.erase(g_arenas.begin() + static_cast<ptrdiff_t>(i));
      break;
    }
  }
}
void FreeRetiredArenasLocked() {
  Arena* a = g_retired_arenas.exchange(nullptr, std::memory_order_acq_rel);
  while (a != nullptr) {
    Arena* next = a->retired_next;
    RemoveArenaLocked(a);
    FreeArena(a);
    a = next;
  }
}

#ifdef _WIN32
void WINAPI ArenaDestructor(void* p) {
#else
void ArenaDestructor(void* p) {
#endif
  if (p == nullptr) return;
  auto* a = static_cast<Arena*>(p);
#ifdef _WIN32
  if (g_slot_index != TLS_OUT_OF_INDEXES) TlsSetValue(g_slot_index, nullptr);
#else
  g_thread_exiting = true;
#endif
  if (!gesher::LockUnlessForkHolds(g_mutex)) {
    a->retired_next = g_retired_arenas.load(std::memory_order_relaxed);
    while (!g_retired_arenas.compare_exchange_weak(a->retired_next, a, std::memory_order_release,
                                                   std::memory_order_relaxed)) {
    }
    return;
  }
#ifndef _WIN32
  // Later destructor passes on this thread use this thread's own fallback
  // arena (see g_thread_exiting); build it now, while the mutex is held.
  if (t_fallback_arena == nullptr) t_fallback_arena = BuildArenaLocked(false);
#endif
  RemoveArenaLocked(a);
  FreeRetiredArenasLocked();
  g_mutex.unlock();
  FreeArena(a);
}

#ifdef _WIN32
BOOL CALLBACK InitSlots(PINIT_ONCE, PVOID, PVOID*) {
  DWORD index = TlsAlloc();
  if (index != TLS_OUT_OF_INDEXES && index < kInlineTlsSlots) {
    g_slot_index = index;
    g_slot_offset = kTebTlsSlots + static_cast<uint32_t>(sizeof(void*)) * index;
  } else if (index != TLS_OUT_OF_INDEXES) {
    TlsFree(index);
  }
  g_fls = FlsAlloc(ArenaDestructor);
  return TRUE;
}

bool EnsureSlots() {
  InitOnceExecuteOnce(&g_once, InitSlots, nullptr, nullptr);
  return g_slot_offset != 0 && g_fls != FLS_OUT_OF_INDEXES;
}
#else
void InitSlots() {
  g_slots_ready = pthread_key_create(&g_arena_key, ArenaDestructor) == 0 &&
                  pthread_key_create(&g_tp_override_key, nullptr) == 0 &&
                  pthread_key_create(&g_tp_override_set_key, nullptr) == 0;
}

bool EnsureSlots() {
  pthread_once(&g_once, InitSlots);
  return g_slots_ready;
}
#endif

// Commits `bytes` below a->tp. Under g_mutex.
bool CommitBelow(Arena* a, size_t bytes) {
  bytes = AlignUp(bytes, HostPage());
  if (bytes <= a->committed) return true;
#ifdef _WIN32
  void* p = VirtualAlloc(reinterpret_cast<void*>(a->tp - bytes), bytes - a->committed,
                         MEM_COMMIT, PAGE_READWRITE);
  if (p == nullptr) return false;
#else
  if (mprotect(reinterpret_cast<void*>(a->tp - bytes), bytes - a->committed,
               PROT_READ | PROT_WRITE) != 0)
    return false;
#endif
  a->committed = bytes;
  return true;
}

// Decommit only the unused tail below every surviving static module. Keep the
// old accounting if Windows refuses the decommit, so later reuse remains safe.
// Under g_mutex; also undoes commits made before a later arena's commit failed.
void TrimCommittedTail() {
  const size_t bytes = AlignUp(g_static_size, HostPage());
  for (Arena* a : g_arenas) {
    if (a->committed <= bytes) continue;
    void* at = reinterpret_cast<void*>(a->tp - a->committed);
    const size_t n = a->committed - bytes;
#ifdef _WIN32
    if (VirtualFree(at, n, MEM_DECOMMIT)) a->committed = bytes;
#else
    if (mprotect(at, n, PROT_NONE) == 0) {
      madvise(at, n, MADV_FREE);
      a->committed = bytes;
    }
#endif
  }
}

void CopyImage(uint8_t* dst, const TlsModule* m) {
  if (m->init_size) std::memcpy(dst, m->init_image, m->init_size);
  if (m->total_size > m->init_size) {
    std::memset(dst + m->init_size, 0, m->total_size - m->init_size);
  }
}

#ifndef _WIN32
// Clears g_building_arena on every exit from a build unless the caller asked
// to keep it (and the build succeeded).
struct BuildStashGuard {
  bool keep = false;
  ~BuildStashGuard() {
    if (!keep) g_building_arena = nullptr;
  }
};
#endif

// Under g_mutex.
Arena* BuildArenaLocked(bool keep_stash) {
#ifndef _WIN32
  BuildStashGuard stash_guard;
#else
  (void)keep_stash;
#endif
  auto* a = new Arena();
#ifdef _WIN32
  a->reservation = static_cast<uint8_t*>(
      VirtualAlloc(nullptr, kStaticReserve + kTcbReserve, MEM_RESERVE, PAGE_NOACCESS));
#else
  {
    void* p = mmap(nullptr, kStaticReserve + kTcbReserve, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    a->reservation = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
  }
#endif
  if (a->reservation == nullptr) {
    delete a;
    return nullptr;
  }
  a->tp = reinterpret_cast<uintptr_t>(a->reservation) + kStaticReserve;
#ifdef _WIN32
  if (VirtualAlloc(reinterpret_cast<void*>(a->tp), kPage, MEM_COMMIT, PAGE_READWRITE) == nullptr ||
      !CommitBelow(a, g_static_size)) {
#else
  if (mprotect(reinterpret_cast<void*>(a->tp), HostPage(), PROT_READ | PROT_WRITE) != 0 ||
      !CommitBelow(a, g_static_size)) {
#endif
    FreeArena(a);
    return nullptr;
  }
  // TCB slots at and above TP. The stack guard is the same value the
  // rewritten %fs:0x28 reads (%gs:0x30, NT_TIB.Self), so code that reaches the
  // slot through the thread pointer agrees with the rewritten prologues. On
  // Darwin there is no rewritten read: the slot itself is the canary source,
  // a per-thread random value.
  void** tcb = reinterpret_cast<void**>(a->tp);
  tcb[kSlotSelf] = reinterpret_cast<void*>(a->tp);
#ifdef _WIN32
  tcb[kSlotStackGuard] = NtCurrentTeb();
#else
  {
    uint64_t guard = 0;
    arc4random_buf(&guard, sizeof(guard));
    if (guard == 0) guard = 0x9e3779b97f4a7c15ull;
    tcb[kSlotStackGuard] = reinterpret_cast<void*>(static_cast<uintptr_t>(guard));
  }
#endif
#ifndef _WIN32
  // Pages committed and TCB written: a handler re-entering during the
  // image copies below may use this TP (see g_building_arena).
  g_building_arena = a;
#endif
  for (const auto& entry : g_modules) {
    const TlsModule* m = entry.second.module;
    if (m->is_static && (m->ready || (entry.second.prepared &&
                                    entry.second.owner_thread == ThreadKey()))) {
      auto* base = reinterpret_cast<uint8_t*>(a->tp + m->tp_offset);
      CopyImage(base, m);
      if (!m->ready) a->module_base.emplace(m->module_id, base);
    }
  }
  FreeRetiredArenasLocked();
  g_arenas.push_back(a);
#ifndef _WIN32
  stash_guard.keep = keep_stash;
#endif
  return a;
}

Arena* BuildArena() {
  std::lock_guard<std::mutex> lock(g_mutex);
#ifndef _WIN32
  // A thread that left while a fork held the mutex could not build its
  // fallback arena; build it at this first locked opportunity.
  if (g_thread_exiting) {
    if (t_fallback_arena == nullptr) t_fallback_arena = BuildArenaLocked(false);
    return t_fallback_arena;
  }
#endif
  return BuildArenaLocked(true);
}

Arena* CurrentArena() {
#ifdef _WIN32
  if (g_fls == FLS_OUT_OF_INDEXES) return nullptr;
  return static_cast<Arena*>(FlsGetValue(g_fls));
#else
  if (!g_slots_ready) return nullptr;
  Arena* a = static_cast<Arena*>(pthread_getspecific(g_arena_key));
  if (a == nullptr && g_thread_exiting) a = t_fallback_arena;
  return a;
#endif
}

#ifdef _WIN32
// The stack's bottom that stays as Windows keeps it (its guarantee, ART's
// protected region, fault_signals.cc's GrowStack rules), above the lowest page.
constexpr size_t kStackBottomKeep = 0x10000;
#endif

// Linux maps a thread's whole stack; Windows commits it a page at a time behind
// a guard page. Code built for Linux moves %rsp past many pages at once (a large
// frame, no probes: libonnxruntime.so's `sub $0x119c0,%rsp`), and with %rsp in
// reserved memory Windows cannot even deliver the fault: the process is ended,
// no handler runs. Commits the reserved pages above the bottom, once per thread
// that runs loaded code, with a guard page below them as Windows would have.
void CommitStack() {
#ifndef _WIN32
  // Darwin maps thread stacks whole; there is no commit-on-demand gap.
  return;
#else
  ULONG_PTR low = 0, high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
  const uintptr_t limit = reinterpret_cast<uintptr_t>(tib->StackLimit);
  const uintptr_t bottom = low + kStackBottomKeep;
  if (bottom + kPage >= limit || limit > high) return;
  for (uintptr_t p = bottom; p < limit;) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) == 0) return;
    uintptr_t end = std::min<uintptr_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress) +
                                            mbi.RegionSize, limit);
    if (mbi.State == MEM_RESERVE) {
      if (VirtualAlloc(reinterpret_cast<void*>(p), end - p, MEM_COMMIT, PAGE_READWRITE) ==
          nullptr) {
        return;
      }
    } else if (mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) != 0) {
      DWORD old;
      VirtualProtect(reinterpret_cast<void*>(p), end - p, PAGE_READWRITE, &old);
    }
    p = end;
  }
  // A stack committed whole already (a thread created with a stack size to
  // commit) keeps its pages as they are.
  MEMORY_BASIC_INFORMATION below;
  if (VirtualQuery(reinterpret_cast<void*>(bottom - kPage), &below, sizeof(below)) != 0 &&
      below.State == MEM_RESERVE &&
      VirtualAlloc(reinterpret_cast<void*>(bottom - kPage), kPage, MEM_COMMIT,
                   PAGE_READWRITE | PAGE_GUARD) != nullptr) {
    tib->StackLimit = reinterpret_cast<void*>(bottom);
  }
#endif
}

}  // namespace

uint32_t TlsThreadPointerSlot() {
  EnsureSlots();
#ifdef _WIN32
  return g_slot_offset;
#else
  // Only the x86-64 %fs rewrite reads a TEB offset; native arm64 reaches
  // the thread pointer through TlsCurrentThreadPointer instead.
  return 0;
#endif
}

uintptr_t TlsCurrentThreadPointer() {
#ifdef _WIN32
  if (g_slot_index == TLS_OUT_OF_INDEXES) return 0;
  return reinterpret_cast<uintptr_t>(TlsGetValue(g_slot_index));
#else
  Arena* a = CurrentArena();
  return a != nullptr ? a->tp : 0;
#endif
}

bool TlsSetupThread();

#ifndef _WIN32
// The thread pointer guest code sees: the __set_tls override when one is
// set, else the arena's. Static TLS addressing must derive from this, or
// mrs-based accesses and __tls_get_addr would name two addresses for one
// variable after a guest __set_tls.
uintptr_t EffectiveTp(Arena* a) {
  if (pthread_getspecific(g_tp_override_set_key) != nullptr)
    return reinterpret_cast<uintptr_t>(pthread_getspecific(g_tp_override_key));
  return a != nullptr ? a->tp : 0;
}
#endif

uintptr_t GesherThreadBlock() {
  if (!EnsureSlots()) return 0;
#ifndef _WIN32
  if (pthread_getspecific(g_tp_override_set_key) != nullptr)
    return reinterpret_cast<uintptr_t>(pthread_getspecific(g_tp_override_key));
  // Re-entry from a signal handler during this thread's first arena
  // build: the building arena's pages are committed, so its TP is
  // usable; taking g_mutex again would deadlock (see g_building_arena).
  if (CurrentArena() == nullptr && g_building_arena != nullptr) return g_building_arena->tp;
#endif
  if (!TlsSetupThread()) return 0;
  uintptr_t tp = TlsCurrentThreadPointer();
  static std::atomic<int> trace_count{0};
  if (trace_count.fetch_add(1) < 20)
    std::fprintf(stderr, "gesher-trace: GesherThreadBlock tp=%llx\n",
                 static_cast<unsigned long long>(tp));
  return tp;
}

void GesherSetThreadBlock(uintptr_t tp) {
  if (!EnsureSlots()) return;
#ifndef _WIN32
  if (!TlsSetupThread()) return;
  Arena* a = CurrentArena();
  if (a == nullptr) return;
  const uintptr_t current = EffectiveTp(a);
  if (tp == current && pthread_getspecific(g_tp_override_set_key) != nullptr) return;
  if (tp != current) {
    // The guest takes over its thread block (bionic thread setup, an ELF
    // executable's own TLS layout): static TLS follows the new pointer.
    // Copy the static region so variable values survive the switch, and
    // drop cached static bases so they are recomputed from the new TP.
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_static_size != 0 && tp >= g_static_size) {
      std::memcpy(reinterpret_cast<void*>(tp - g_static_size),
                  reinterpret_cast<const void*>(current - g_static_size), g_static_size);
    }
    for (auto it = a->module_base.begin(); it != a->module_base.end();) {
      auto entry = g_modules.find(it->first);
      if (entry != g_modules.end() && entry->second.module->is_static)
        it = a->module_base.erase(it);
      else
        ++it;
    }
    for (auto it = a->published_base.begin(); it != a->published_base.end();) {
      auto entry = g_modules.find(it->first);
      if (entry != g_modules.end() && entry->second.module->is_static)
        it = a->published_base.erase(it);
      else
        ++it;
    }
  }
  pthread_setspecific(g_tp_override_key, reinterpret_cast<void*>(tp));
  pthread_setspecific(g_tp_override_set_key, reinterpret_cast<void*>(uintptr_t{1}));
#else
  (void)tp;
#endif
}

bool TlsAssignModule(TlsModule* m, bool executable) {
  if (m == nullptr) return false;
  if (!m->present) return true;
  if (m->init_size > m->total_size || (m->init_size != 0 && m->init_image == nullptr)) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  size_t align = m->align ? m->align : 1;
  if ((align & (align - 1)) != 0) return false;
  if (m->module_id != 0) {
    auto existing = g_modules.find(m->module_id);
    if (existing == g_modules.end() || existing->second.module != m ||
        (!m->ready && existing->second.owner_thread != ThreadKey())) return false;
    return !executable || (m->is_static && m->tp_offset == -static_cast<int64_t>(AlignUp(m->total_size, align)));
  }
  // Never wrap to a previously issued id, even after many failed loads.
  if (m->ready || g_next_module_id == 0) return false;
  if (executable && (g_static_size != 0 || align > kPage ||
                     m->total_size > kStaticReserve ||
                     (reinterpret_cast<uintptr_t>(m->init_image) & (align - 1)) != 0))
    return false;
  // Static offsets cannot move after publication. Find an aligned gap among
  // live extents instead of consuming a bump cursor: an outer failed load can
  // leave a hole above an independent module committed by its IFUNC callback.
  // Deriving gaps from the live registry also coalesces adjacent retired spans
  // without retaining allocation records that refer to discarded modules.
  bool fits = false;
  size_t extent = 0;
  if (align <= kPage && m->total_size <= kStaticReserve) {
    std::vector<std::pair<size_t, size_t>> occupied;
    occupied.reserve(g_modules.size());
    for (const auto& entry : g_modules) {
      const TlsModule* other = entry.second.module;
      if (!other->is_static) continue;
      const size_t end = static_cast<size_t>(-other->tp_offset);
      occupied.emplace_back(end - other->total_size, end);
    }
    std::sort(occupied.begin(), occupied.end());
    size_t cursor = 0;
    auto gap = [&](size_t end) {
      if (cursor > end || m->total_size > end - cursor) return false;
      extent = AlignUp(cursor + m->total_size, align);
      return extent <= end;
    };
    for (const auto& range : occupied) {
      if (gap(range.first)) { fits = true; break; }
      cursor = std::max(cursor, range.second);
    }
    if (!fits) fits = gap(kStaticReserve);
  }
  if (fits) {
    for (Arena* a : g_arenas) {
      if (!CommitBelow(a, std::max(g_static_size, extent))) {
        fits = false;
        TrimCommittedTail();
        break;
      }
    }
  }
  if (executable && !fits) return false;
  m->module_id = g_next_module_id++;
  if (fits) {
    m->is_static = true;
    m->tp_offset = -static_cast<int64_t>(extent);
    g_static_size = std::max(g_static_size, extent);
  } else {
    m->is_static = false;
    m->tp_offset = 0;
  }
  g_modules.emplace(m->module_id, ModuleRecord{m, ThreadKey()});
  return true;
}

bool TlsPrepareModule(TlsModule* m) {
  if (m == nullptr) return false;
  if (!m->present) return true;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto entry = g_modules.find(m->module_id);
  if (entry == g_modules.end() || entry->second.module != m || m->ready ||
      entry->second.owner_thread != ThreadKey()) return false;
  entry->second.prepared = true;
  // A parent's IFUNC can use a linked child's initial-exec TLS directly.
  // Prepare only this thread; a later Arena on this thread also sees the
  // prepared image. Foreign Arenas remain excluded until graph publication.
  Arena* a = CurrentArena();
  if (m->is_static && a != nullptr && a->module_base.count(m->module_id) == 0) {
#ifndef _WIN32
    auto* base = reinterpret_cast<uint8_t*>(static_cast<intptr_t>(EffectiveTp(a)) + m->tp_offset);
#else
    auto* base = reinterpret_cast<uint8_t*>(a->tp + m->tp_offset);
#endif
    CopyImage(base, m);
    a->module_base.emplace(m->module_id, base);
  }
  return true;
}

void TlsPublishModule(TlsModule* m) {
  if (m == nullptr || !m->present) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto entry = g_modules.find(m->module_id);
  if (entry == g_modules.end() || entry->second.module != m || m->ready ||
      entry->second.owner_thread != ThreadKey()) return;
  m->ready = true;
  if (!m->is_static) return;
  // Preserve private resolver writes on the owner. Other existing threads
  // receive the initial image only after the complete graph has succeeded.
  for (Arena* a : g_arenas) {
    if (a->module_base.count(m->module_id) == 0)
      CopyImage(reinterpret_cast<uint8_t*>(a->tp + m->tp_offset), m);
  }
}

bool TlsRollbackModule(TlsModule* m) {
  if (m == nullptr) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto entry = g_modules.find(m->module_id);
  if (entry == g_modules.end() || entry->second.module != m || m->ready ||
      entry->second.owner_thread != ThreadKey()) return false;
  for (Arena* a : g_arenas) {
    auto cached = a->module_base.find(m->module_id);
    if (cached != a->module_base.end()) {
      if (!m->is_static) {
        auto dynamic = std::find(a->dynamic.begin(), a->dynamic.end(), cached->second);
        if (dynamic != a->dynamic.end()) a->dynamic.erase(dynamic);
        AlignedFree(cached->second);
      }
      a->module_base.erase(cached);
    }
    if (m->is_static && m->total_size != 0) {
      // A page can also contain a surviving module; clear only this allocation.
      std::memset(reinterpret_cast<void*>(a->tp + m->tp_offset), 0, m->total_size);
    }
  }
  g_modules.erase(entry);
  m->module_id = 0;
  m->tp_offset = 0;
  m->is_static = false;
  // An IFUNC may have committed a newer, independent library during this load.
  // Reclaim only space below all survivors, never a saved global checkpoint.
  g_static_size = 0;
  for (const auto& live : g_modules) {
    const TlsModule* other = live.second.module;
    if (other->is_static) {
      g_static_size = std::max(g_static_size, static_cast<size_t>(-other->tp_offset));
    }
  }
  TrimCommittedTail();
  return true;
}

int64_t TlsTpOffset(const TlsModule& m) { return m.tp_offset; }

#ifndef _WIN32
// Clears the building-arena stash on every exit from the arena setup below
// (success, failure), so it never outlives the build it covered.
struct BuildingArenaScope {
  ~BuildingArenaScope() { g_building_arena = nullptr; }
};
#endif

bool TlsSetupThread() {
  if (!EnsureSlots()) return false;
  Arena* a = CurrentArena();
  if (a == nullptr) {
#ifndef _WIN32
    BuildingArenaScope building_scope;
#endif
    a = BuildArena();
    if (a == nullptr) return false;
#ifdef _WIN32
    FlsSetValue(g_fls, a);
#else
    // An exiting thread uses its own fallback arena through CurrentArena;
    // setting the key again would only schedule another destructor pass for
    // an arena that must not be freed.
    if (!g_thread_exiting) pthread_setspecific(g_arena_key, a);
#endif
    CommitStack();
  }
#ifdef _WIN32
  TlsSetValue(g_slot_index, reinterpret_cast<void*>(a->tp));
#endif
  // Native arm64: TPIDR_EL0 belongs to XNU (rewritten per context switch
  // with per-CPU info), so the guest thread pointer lives in the TSD
  // arena slot above; the loader rewrites guest mrs/msr tpidr_el0 sites
  // to stubs calling GesherThreadBlock/GesherSetThreadBlock.
  return true;
}

void* TlsGetAddr(size_t module_id, size_t offset) {
  Arena* a = CurrentArena();
  if (a == nullptr) {
    if (!TlsSetupThread()) return nullptr;
    a = CurrentArena();
  }
  const auto published = a->published_base.find(module_id);
  if (published != a->published_base.end()) return published->second + offset;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto entry = g_modules.find(module_id);
  if (entry == g_modules.end()) return nullptr;
  const TlsModule* m = entry->second.module;
  // Provisional cached addresses still require the owner check: an IFUNC can
  // resolve pending TLS, but another thread cannot observe that transaction.
  if (!m->ready && entry->second.owner_thread != ThreadKey()) return nullptr;
  auto cached = a->module_base.find(module_id);
  if (cached != a->module_base.end()) {
    uint8_t* base = cached->second;
    if (m->ready) a->published_base.insert(a->module_base.extract(cached));
    return base + offset;
  }
  uint8_t* base;
  if (m->is_static) {
#ifndef _WIN32
    base = reinterpret_cast<uint8_t*>(static_cast<intptr_t>(EffectiveTp(a)) + m->tp_offset);
#else
    base = reinterpret_cast<uint8_t*>(a->tp + m->tp_offset);
#endif
    // General-dynamic access during the owner's relocation uses the initial
    // image, like a dynamic-only module. Caching preserves resolver writes
    // across later preparation and publication.
    if (!m->ready) CopyImage(base, m);
  } else {
    // Dynamic-only module: this thread's own copy, made on first use.
    size_t align = m->align < sizeof(void*) ? sizeof(void*) : m->align;
    base = static_cast<uint8_t*>(AlignedAlloc(m->total_size ? m->total_size : 1, align));
    if (base == nullptr) return nullptr;
    CopyImage(base, m);
    a->dynamic.push_back(base);
  }
  if (m->ready) a->published_base.emplace(module_id, base);
  else a->module_base.emplace(module_id, base);
  return base + offset;
}

}  // namespace gesher::elf

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): ELF TLS in a forked child.
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_mutex);
#endif

// C-linkage accessors for AOSP code (bionic tls.h under __APPLE__ routes
// __get_tls/__set_tls here; ART and bionic TUs link against these).
extern "C" void* gesher_thread_block() {
  return reinterpret_cast<void*>(gesher::elf::GesherThreadBlock());
}

extern "C" void gesher_set_thread_block(void* tls) {
  gesher::elf::GesherSetThreadBlock(reinterpret_cast<uintptr_t>(tls));
}
