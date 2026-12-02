// gesher: the fork-lock registry on Darwin (gesher/fork.h). Darwin has a
// real fork, so there is no clone and no exit gate; the registry's try-loop
// is the same as fork_locks.cc's: take every registered lock or none, retry
// until the timeout. process_darwin.cc drains it around fork().
#include <gesher/fork.h>

#include <errno.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace gesher {
namespace {

struct Entry {
  int order;
  const char* name;
  ForkLockGet get;
  const ForkLockOps* ops;
};

bool (*g_extra_try)() = nullptr;
bool (*g_round_begin)() = nullptr;
void (*g_round_end)() = nullptr;

std::mutex g_registry_mutex;
std::vector<Entry> g_entries;
std::atomic<bool> g_fork_set_held{false};
std::mutex g_helper_lock;

uint64_t NowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

}  // namespace

void SetForkExtraTry(bool (*extra_try)(), void (*extra_release)(), bool (*round_begin)(),
                     void (*round_end)()) {
  (void)extra_release;  // a failed round releases by round_end's contract
  g_extra_try = extra_try;
  g_round_begin = round_begin;
  g_round_end = round_end;
}

void RegisterForkLock(int order, const char* name, ForkLockGet get, const ForkLockOps* ops) {
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  g_entries.push_back({order, name, get, ops});
}

int AcquireForkLocks(bool (*extra_try)(), void (*extra_release)(), unsigned timeout_ms,
                     bool (*round_begin)(), void (*round_end)()) {
  if (extra_try == nullptr) extra_try = g_extra_try;
  if (round_begin == nullptr) round_begin = g_round_begin;
  if (round_end == nullptr) round_end = g_round_end;
  std::vector<Entry> entries;
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    entries = g_entries;
  }
  std::stable_sort(entries.begin(), entries.end(),
                   [](const Entry& a, const Entry& b) { return a.order < b.order; });
  const uint64_t deadline = NowMs() + timeout_ms;
  while (true) {
    if (round_begin != nullptr && !round_begin()) {
      if (NowMs() >= deadline) {
        errno = EAGAIN;
        return -1;
      }
      continue;
    }
    std::vector<Entry> taken;
    bool complete = true;
    for (const Entry& entry : entries) {
      void* lock = entry.get();
      if (lock == nullptr) continue;
      if (!entry.ops->try_lock(lock)) {
        complete = false;
        break;
      }
      taken.push_back(entry);
    }
    if (complete && extra_try != nullptr && !extra_try()) complete = false;
    if (!complete && extra_release != nullptr && extra_try != nullptr) {
      // extra_try succeeded only when complete stayed true through it; a
      // failed round past it is undone by round_end's contract. Nothing to
      // release here.
    }
    if (complete) {
      g_fork_set_held.store(true, std::memory_order_release);
      return 0;
    }
    for (auto it = taken.rbegin(); it != taken.rend(); ++it) {
      it->ops->unlock(it->get());
    }
    if (round_end != nullptr) round_end();
    if (NowMs() >= deadline) {
      errno = EAGAIN;
      return -1;
    }
    struct timespec pause_ts{0, 1000 * 1000};
    nanosleep(&pause_ts, nullptr);
  }
}

void ReleaseForkLocks(bool child) {
  std::vector<Entry> entries;
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    entries = g_entries;
  }
  std::stable_sort(entries.begin(), entries.end(),
                   [](const Entry& a, const Entry& b) { return a.order < b.order; });
  if (child) {
    for (const Entry& entry : entries) {
      void* lock = entry.get();
      if (lock != nullptr) entry.ops->child(lock);
    }
  } else {
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
      void* lock = it->get();
      if (lock != nullptr) it->ops->unlock(lock);
    }
  }
  g_fork_set_held.store(false, std::memory_order_release);
}

bool ForkSetHeld() { return g_fork_set_held.load(std::memory_order_acquire); }

// No exit gate on Darwin: a real fork does not wait for exiting threads.
void ThreadLeaving() {}

std::mutex& ForkHelperLock() { return g_helper_lock; }

void RecursiveMutexChild(void* lock) {
  // The forking thread may hold it; the child's copy is rebuilt owned by
  // the child's thread (depth beyond the fork set's own take is the
  // loader's own-ops case; std::recursive_mutex registrations here are
  // depth-1 at fork).
  new (lock) std::recursive_mutex();
  static_cast<std::recursive_mutex*>(lock)->lock();
}

}  // namespace gesher
