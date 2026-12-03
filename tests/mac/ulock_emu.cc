// In-memory __ulock_wait/__ulock_wake for the futex EINTR host test.
// Defining these symbols in the test binary replaces the kernel
// boundary for futex_darwin.cc's calls within this binary only (on
// macOS they interpose libSystem's for this executable's own
// references); no production code is changed. See ulock_emu.h for the
// contract modelled.
#include "ulock_emu.h"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <vector>

#if !defined(__APPLE__)
#include <sys/syscall.h>
#endif
#include <unistd.h>

namespace {

constexpr uint32_t kUlWakeAll = 0x00000100;

struct Ticket {
  std::condition_variable cv;
  bool woken = false;
  std::thread::id tid;
};

std::mutex g_mutex;
std::map<const void*, std::vector<Ticket*>> g_sleepers;
std::set<std::thread::id> g_eintr_pending;

void EraseTicket(const void* addr, Ticket* ticket) {
  auto& tickets = g_sleepers[addr];
  for (auto it = tickets.begin(); it != tickets.end(); ++it) {
    if (*it == ticket) {
      tickets.erase(it);
      break;
    }
  }
  if (tickets.empty()) g_sleepers.erase(addr);
}

}  // namespace

void InjectEintr(std::thread::id tid) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_eintr_pending.insert(tid);
  for (auto& [addr, tickets] : g_sleepers) {
    (void)addr;
    for (Ticket* ticket : tickets) {
      if (ticket->tid == tid) ticket->cv.notify_all();
    }
  }
}

int UlockSleepers(const volatile void* addr) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_sleepers.find(const_cast<const void*>(addr));
  return it == g_sleepers.end() ? 0 : static_cast<int>(it->second.size());
}

extern "C" int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us) {
  (void)operation;
  std::unique_lock<std::mutex> lock(g_mutex);
  // Atomic compare at entry, as UL_COMPARE_AND_WAIT does.
  if (static_cast<uint64_t>(*static_cast<volatile uint32_t*>(addr)) != value) return -EAGAIN;
  Ticket ticket;
  ticket.tid = std::this_thread::get_id();
  g_sleepers[addr].push_back(&ticket);
  auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
  int result;
  while (true) {
    if (ticket.woken) {
      result = 0;
      break;
    }
    if (g_eintr_pending.erase(ticket.tid) > 0) {
      result = -EINTR;
      break;
    }
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      result = -ETIMEDOUT;
      break;
    }
    // Short slices so EINTR injection and wake are both prompt.
    auto slice = std::min<std::chrono::steady_clock::duration>(
        deadline - now, std::chrono::milliseconds(1));
    ticket.cv.wait_for(lock, slice);
  }
  EraseTicket(addr, &ticket);
  return result;
}

extern "C" int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value) {
  (void)wake_value;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_sleepers.find(addr);
  if (it == g_sleepers.end() || it->second.empty()) return -ENOENT;
  if ((operation & kUlWakeAll) != 0) {
    for (Ticket* ticket : it->second) {
      ticket->woken = true;
      ticket->cv.notify_all();
    }
  } else {
    // One arbitrary sleeper: the most recent, to model that the kernel
    // does not promise FIFO.
    Ticket* ticket = it->second.back();
    ticket->woken = true;
    ticket->cv.notify_all();
  }
  return 0;
}

#if !defined(__APPLE__)
// glibc has no pthread_threadid_np; futex_darwin.cc calls it for the
// current thread's tid. On macOS libSystem's real one is used.
extern "C" int pthread_threadid_np(pthread_t /*thread*/, uint64_t* thread_id) {
  *thread_id = static_cast<uint64_t>(syscall(SYS_gettid));
  return 0;
}
#endif

namespace gesher {
// The stub above returns Linux-numbered errors (this TU compiles
// against the shim <errno.h>), so the Darwin-to-Linux translation
// production applies to real kernel returns is the identity at this
// replaced boundary.
int ErrnoFromHost(unsigned long host_error) { return static_cast<int>(host_error); }
}  // namespace gesher
