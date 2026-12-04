// Host logic test for the QueueWait/PiLock EINTR slice (F70).
//
// futex_darwin.cc is compiled unmodified and linked against the
// in-memory ulock emulation in ulock_emu.cc, which replaces the kernel
// boundary: __ulock_wait returns 0 for a wake, -EINTR for an injected
// host signal, -EAGAIN on compare mismatch and -ETIMEDOUT on timeout.
// Everything above that boundary — QueueWait, PiLock, UlockWait and the
// gesher_futex_interrupt_* registry — is the production code, so the
// directed-wake, registration-race, PI-ownership and consume-first
// (A-2) behaviours get execution proof the macos-probe's plain waits
// cannot give. The signal_darwin.cc attach/detach ordering swap itself
// stays review-evidence only; this TU does not compile signal_darwin.cc.
//
// Scenario map (Britney's six + the A6 four):
//   S1/S2  signal requested before the wait, consumed exactly once
//   S3     directed wake hits the named waiter only (two waiters, same
//          word, different cells)
//   S4/S5  registration race: a request racing wait registration is
//          never lost (queue and ulock paths)
//   S6/S7  PI interrupt and timeout clear FUTEX_WAITERS
//   S8     PI ownership-vs-interrupt race: exactly one consistent
//          outcome; ownership consumes the interrupt at the boundary
//   S9     detach-window nudge does not poison the next attach
//   S10    published ulock address cleared on exit
//   S11    ulock wake without a store returns 0, never re-waits (A-2)
//   S12    queue wake without a store returns 0 (A-2)
//   S13/14 EAGAIN outranks a pending interrupt at entry
//   S15    acquiring a free PI lock does not consume an interrupt
//   S16    two ulock waiters, one directed interrupt
//   S17    plain FUTEX_WAKE never wakes a PI waiter
//   S18/19 post-registration recheck: word first, then the cell — a
//          signal landing between entry-consume and address-set
//   S20    PI ownership exit consumes the flag (deterministic)
//   S21    host-signal EINTR through the ulock stub
//   S22    timeout sanity; S23 wake-count semantics
//   S24    CMP_REQUEUE_PI: timeout slot is val2, never a timespec
//
// Host-run recipe (Linux): the probe builds this on macOS directly.
// On Linux the patch alone does not compile as-is — futex_interrupt.h
// takes its Windows branch without __APPLE__, CurrentTid's
// pthread_threadid_np(nullptr) fails where pthread_t is an unsigned
// long, and ulock_emu.cc's definitions sit under __APPLE__. The
// working Linux recipe: compile the test and futex_darwin.cc with
// -D__APPLE__, compile ulock_emu.cc plain, and use a nullptr->0
// stand-in for pthread_threadid_np's first argument (behaviourally
// nil — the tid value is only compared for equality). macOS builds
// are unaffected by any of this.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <random>
#include <thread>

#if !defined(__APPLE__)
#include <sys/syscall.h>
#endif
#include <unistd.h>

#include <gesher/futex_interrupt.h>
#include <linux/futex.h>

#include "ulock_emu.h"

#if defined(__APPLE__)
extern "C" int pthread_threadid_np(pthread_t thread, uint64_t* thread_id);
#endif

namespace gesher {
int Futex(volatile int* addr, int op, int val, const struct timespec* timeout,
          volatile int* addr2, int val3);
}  // namespace gesher

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const char* name) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL %s\n", name);
  }
}

timespec RelMs(long ms) { return timespec{ms / 1000, (ms % 1000) * 1000000}; }

timespec AbsMs(long ms) {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  int64_t ns = now.tv_sec * 1000000000LL + now.tv_nsec + ms * 1000000LL;
  return timespec{static_cast<time_t>(ns / 1000000000LL), static_cast<long>(ns % 1000000000LL)};
}

timespec AbsMsReal(long ms) {
  timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  int64_t ns = now.tv_sec * 1000000000LL + now.tv_nsec + ms * 1000000LL;
  return timespec{static_cast<time_t>(ns / 1000000000LL), static_cast<long>(ns % 1000000000LL)};
}

int QueueWait(volatile int* word, int expected, uint32_t bitset, long timeout_ms) {
  timespec timeout = AbsMs(timeout_ms);
  return gesher::Futex(word, FUTEX_WAIT_BITSET, expected, &timeout, nullptr,
                       static_cast<int>(bitset));
}

int UlockWait(volatile int* word, int expected, long timeout_ms) {
  timespec timeout = RelMs(timeout_ms);
  return gesher::Futex(word, FUTEX_WAIT, expected, &timeout, nullptr, 0);
}

int Wake(volatile int* word, int count) {
  return gesher::Futex(word, FUTEX_WAKE, count, nullptr, nullptr, 0);
}

int WakeBitset(volatile int* word, int count, uint32_t bitset) {
  return gesher::Futex(word, FUTEX_WAKE_BITSET, count, nullptr, nullptr,
                       static_cast<int>(bitset));
}

int PiLock(volatile int* word, long timeout_ms) {
  // FUTEX_LOCK_PI deadlines are absolute on CLOCK_REALTIME (LOCK_PI2's
  // are monotonic); a monotonic deadline here would test a contract
  // no caller uses.
  timespec timeout = AbsMsReal(timeout_ms);
  return gesher::Futex(word, FUTEX_LOCK_PI, 0, &timeout, nullptr, 0);
}

int PiLock2(volatile int* word, long timeout_ms) {
  // Bionic's PI timedlock path: FUTEX_LOCK_PI2, monotonic deadline.
  timespec timeout = AbsMs(timeout_ms);
  return gesher::Futex(word, FUTEX_LOCK_PI2, 0, &timeout, nullptr, 0);
}

int PiUnlock(volatile int* word) {
  return gesher::Futex(word, FUTEX_UNLOCK_PI, 0, nullptr, nullptr, 0);
}

int32_t MyTid() {
  // The tid the PI word carries: production futex code writes
  // LinuxTid() (the guest's gettid()), never a raw host thread id.
  return static_cast<int32_t>(gesher::LinuxTid());
}

struct Waiter {
  gesher_futex_interrupt cell = GESHER_FUTEX_INTERRUPT_INIT;
  std::atomic<bool> started{false};
  std::atomic<bool> done{false};
  std::atomic<int> rc{-99};
  std::atomic<int> err{0};
  std::atomic<int32_t> tid{0};
  std::thread::id thread_id;
  std::thread thread;

  std::atomic<bool> go{true};

  template <typename Fn>
  void StartGated(Fn fn) {
    go.store(false);
    Start(fn);
  }

  template <typename Fn>
  void Start(Fn fn) {
    thread = std::thread([this, fn] {
      tid.store(MyTid());
      thread_id = std::this_thread::get_id();
      gesher_futex_interrupt_attach(&cell);
      started.store(true);
      // Optional gate (S18/S19): hold the waiter between attach and the
      // futex call so the test can take the cell lock first.
      while (!go.load()) std::this_thread::sleep_for(std::chrono::microseconds(50));
      int result = fn();
      err.store(errno);
      rc.store(result);
      done.store(true);
      gesher_futex_interrupt_attach(nullptr);
    });
  }

  void Join() {
    if (thread.joinable()) thread.join();
  }

  bool Published() {
    pthread_mutex_lock(&cell.lock);
    bool published = cell.waiter != nullptr;
    pthread_mutex_unlock(&cell.lock);
    return published;
  }

  int32_t Requested() { return __atomic_load_n(&cell.requested, __ATOMIC_ACQUIRE); }
};

template <typename Pred>
bool WaitFor(Pred pred, long timeout_ms = 3000) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  return pred();
}

void SleepMs(long ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// S1/S2: a signal requested before the wait is consumed exactly once.
void TestSignalBeforeWait() {
  gesher_futex_interrupt cell = GESHER_FUTEX_INTERRUPT_INIT;
  gesher_futex_interrupt_attach(&cell);
  volatile int word = 0;
  gesher_futex_interrupt_request(&cell);
  std::printf("diag: S1 queue wait 1 enter\n"); std::fflush(stdout);
  Check(QueueWait(&word, 0, 0x1, 2000) == -1 && errno == EINTR,
        "S1 queue: pre-wait signal gives EINTR");
  std::printf("diag: S1 queue wait 2 enter\n"); std::fflush(stdout);
  Check(QueueWait(&word, 0, 0x1, 200) == -1 && errno == ETIMEDOUT,
        "S1 queue: consumed once, next wait times out");
  gesher_futex_interrupt_request(&cell);
  std::printf("diag: S2 ulock wait 1 enter\n"); std::fflush(stdout);
  Check(UlockWait(&word, 0, 2000) == -1 && errno == EINTR,
        "S2 ulock: pre-wait signal gives EINTR");
  std::printf("diag: S2 ulock wait 2 enter\n"); std::fflush(stdout);
  Check(UlockWait(&word, 0, 200) == -1 && errno == ETIMEDOUT,
        "S2 ulock: consumed once, next wait times out");
  gesher_futex_interrupt_attach(nullptr);
}

// S3 (A-1): the directed wake hits the named waiter only.
void TestTargetedWake() {
  volatile int word = 0;
  Waiter a, b;
  a.Start([&] { return QueueWait(&word, 0, 0x1, 3000); });
  b.Start([&] { return QueueWait(&word, 0, 0x2, 3000); });
  Check(WaitFor([&] { return a.Published() && b.Published(); }), "S3 both waiters published");
  gesher_futex_interrupt_request(&b.cell);
  b.Join();
  Check(b.rc == -1 && b.err == EINTR, "S3 targeted waiter gets EINTR");
  Check(b.Requested() == 0, "S3 targeted waiter's flag consumed on exit");
  SleepMs(100);
  Check(!a.done.load(), "S3 co-waiter untouched by directed wake");
  WakeBitset(&word, 1, 0x1);
  a.Join();
  Check(a.rc == 0, "S3 co-waiter wakes normally afterwards");
  // B's next wait on the same cell is not poisoned.
  std::atomic<int> b2_rc{-99};
  std::atomic<int> b2_err{0};
  std::thread b2([&] {
    gesher_futex_interrupt_attach(&b.cell);
    b2_rc.store(QueueWait(&word, 0, 0x2, 200));
    b2_err.store(errno);
    gesher_futex_interrupt_attach(nullptr);
  });
  b2.join();
  Check(b2_rc == -1 && b2_err == ETIMEDOUT, "S3 targeted waiter's next wait not poisoned");
}

// S4/S5: registration race — a request racing wait registration is
// never lost (100 iterations each path).
void TestRegistrationRace() {
  std::mt19937 rng(12345);
  for (int path = 0; path < 2; ++path) {
    int eintr = 0;
    for (int i = 0; i < 100; ++i) {
      volatile int word = 0;
      Waiter w;
      if (path == 0) {
        w.Start([&] { return QueueWait(&word, 0, 0x1, 3000); });
      } else {
        w.Start([&] { return UlockWait(&word, 0, 3000); });
      }
      WaitFor([&] { return w.started.load(); });
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
      gesher_futex_interrupt_request(&w.cell);
      w.Join();
      if (w.rc == -1 && w.err == EINTR) ++eintr;
    }
    Check(eintr == 100, path == 0 ? "S4 queue registration race: EINTR 100/100"
                                  : "S5 ulock registration race: EINTR 100/100");
  }
}

// S6/S7: PI interrupt and timeout clear FUTEX_WAITERS.
void TestPiInterruptAndTimeout() {
  volatile int word = 0;
  Check(PiLock(&word, 1000) == 0, "S6 owner acquires");
  int32_t owner = MyTid();
  Waiter w;
  w.Start([&] { return PiLock(&word, 3000); });
  Check(WaitFor([&] { return w.Published(); }), "S6 PI waiter published");
  gesher_futex_interrupt_request(&w.cell);
  w.Join();
  Check(w.rc == -1 && w.err == EINTR, "S6 PI waiter gets EINTR");
  Check(word == owner, "S6 FUTEX_WAITERS cleared after PI EINTR");
  Check(PiUnlock(&word) == 0 && word == 0, "S6 owner unlocks cleanly");

  Check(PiLock(&word, 1000) == 0, "S7 owner re-acquires");
  Waiter w2;
  w2.Start([&] { return PiLock(&word, 200); });
  w2.Join();
  Check(w2.rc == -1 && w2.err == ETIMEDOUT, "S7 PI waiter times out");
  Check(word == owner, "S7 FUTEX_WAITERS cleared after PI timeout");
  Check(PiUnlock(&word) == 0, "S7 owner unlocks");

  // LOCK_PI2 (bionic's PI timedlock): a contended timed lock must
  // report ETIMEDOUT at its monotonic deadline, not ENOSYS.
  Check(PiLock(&word, 1000) == 0, "S7 owner re-acquires for LOCK_PI2");
  Waiter w3;
  w3.Start([&] { return PiLock2(&word, 200); });
  w3.Join();
  Check(w3.rc == -1 && w3.err == ETIMEDOUT, "S7 LOCK_PI2 waiter times out");
  Check(word == owner, "S7 FUTEX_WAITERS cleared after LOCK_PI2 timeout");
  Check(PiUnlock(&word) == 0, "S7 owner unlocks after LOCK_PI2");
}

// S8 (M1): ownership-vs-interrupt race. Exactly one consistent
// outcome per iteration; the owns outcome consumes `requested` at
// the return boundary (the shim delivers the signal there), so the
// next wait must not be poisoned.
void TestPiOwnershipRace() {
  int owns = 0, eintr = 0, inconsistent = 0, iterations = 0;
  for (int i = 0; i < 100; ++i) {
    iterations = i + 1;
    volatile int word = 0;
    PiLock(&word, 1000);
    Waiter w;
    std::atomic<bool> request_issued{false};
    w.Start([&] {
      int result = PiLock(&word, 3000);
      if (result == 0) {
        // Ownership won. M1: an interrupt requested before this return
        // boundary is consumed here (the shim delivers it at the
        // boundary); one requested after the boundary is a new signal
        // and must EINTR the next wait exactly once. Even iterations
        // issue the request while the waiter is blocked, so the
        // consumed outcome is deterministic there; odd iterations race
        // the boundary, so either consistent pair is accepted — but
        // never a flag left set after an EINTR, and never an EINTR
        // with the flag already clear.
        WaitFor([&] { return request_issued.load(); });
        if (i % 2 == 0) {
          if (w.Requested() != 0) return -100;
          if (QueueWait(&word, word, 0x1, 200) != -1 || errno != ETIMEDOUT) return -101;
        } else if (w.Requested() == 0) {
          if (QueueWait(&word, word, 0x1, 200) != -1 || errno != ETIMEDOUT) return -101;
        } else {
          if (QueueWait(&word, word, 0x1, 200) != -1 || errno != EINTR) return -101;
          if (w.Requested() != 0) return -103;
        }
        if (PiUnlock(&word) != 0) return -102;
        return 0;
      }
      return result;
    });
    if (!WaitFor([&] { return w.Published(); })) {
      // The waiter never published: its PiLock returned without
      // blocking (or is stuck before publishing). This iteration has
      // already burned one full WaitFor deadline, and the scenario
      // has failed, so stop here instead of paying that deadline on
      // every remaining iteration and tripping the watchdog.
      ++inconsistent;
      request_issued.store(true);
      PiUnlock(&word);
      w.Join();
      break;
    }
    if (i % 2 == 0) {
      gesher_futex_interrupt_request(&w.cell);
      request_issued.store(true);
      std::this_thread::sleep_for(std::chrono::microseconds(50));
      PiUnlock(&word);
    } else {
      PiUnlock(&word);
      std::this_thread::sleep_for(std::chrono::microseconds(50));
      gesher_futex_interrupt_request(&w.cell);
      request_issued.store(true);
    }
    w.Join();
    if (w.rc == 0) {
      ++owns;
      if (word != 0) ++inconsistent;
    } else if (w.rc == -1 && w.err == EINTR) {
      ++eintr;
      if (word != 0) ++inconsistent;
      if (w.Requested() != 0) ++inconsistent;
    } else {
      ++inconsistent;
      std::printf("S8 iter %d: rc=%d err=%d word=%d requested=%d\n", i, w.rc.load(), w.err.load(),
                  word, w.Requested());
    }
  }
  std::printf("S8 outcomes: iterations=%d owns=%d eintr=%d inconsistent=%d\n", iterations, owns,
              eintr, inconsistent);
  Check(inconsistent == 0 && iterations == 100,
        "S8 ownership race: exactly one consistent outcome in every iteration");
  Check(owns > 0, "S8 ownership outcome exercised");
}

// S9: a nudge in the detach window does not poison the next attach.
void TestDetachWindow() {
  gesher_futex_interrupt cell = GESHER_FUTEX_INTERRUPT_INIT;
  volatile int word = 0;
  gesher_futex_interrupt_attach(&cell);
  gesher_futex_interrupt_attach(nullptr);
  gesher_futex_interrupt_request(&cell);
  gesher_futex_interrupt_attach(&cell);
  std::printf("diag: S1 queue wait 2 enter\n"); std::fflush(stdout);
  Check(QueueWait(&word, 0, 0x1, 200) == -1 && errno == ETIMEDOUT,
        "S9 detach-window nudge cleared by next attach");
  gesher_futex_interrupt_attach(nullptr);
}

// S10: the published ulock address is cleared on exit.
void TestUlockUnpublish() {
  volatile int word = 0;
  Waiter w;
  w.Start([&] { return UlockWait(&word, 0, 3000); });
  Check(WaitFor([&] { return UlockSleepers(&word) == 1; }), "S10 ulock sleeper registered");
  Wake(&word, 1);
  w.Join();
  Check(w.rc == 0, "S10 ulock wake returns 0");
  pthread_mutex_lock(&w.cell.lock);
  bool cleared = w.cell.address == nullptr && w.cell.waiter == nullptr;
  pthread_mutex_unlock(&w.cell.lock);
  Check(cleared, "S10 published address cleared after UlockWait");
}

// S11/S12 (A-2): a wake without a store returns 0, never re-waits.
void TestWakeWithoutStore() {
  volatile int word = 0;
  Waiter w;
  w.Start([&] { return UlockWait(&word, 0, 3000); });
  WaitFor([&] { return UlockSleepers(&word) == 1; });
  Wake(&word, 1);
  w.Join();
  Check(w.rc == 0, "S11 ulock wake without store returns 0");

  Waiter q;
  q.Start([&] { return QueueWait(&word, 0, 0x1, 3000); });
  WaitFor([&] { return q.Published(); });
  WakeBitset(&word, 1, 0x1);
  q.Join();
  Check(q.rc == 0, "S12 queue wake without store returns 0");
}

// S13/S14: EAGAIN outranks a pending interrupt at entry.
void TestEagainPrecedence() {
  gesher_futex_interrupt cell = GESHER_FUTEX_INTERRUPT_INIT;
  gesher_futex_interrupt_attach(&cell);
  volatile int word = 1;
  gesher_futex_interrupt_request(&cell);
  Check(QueueWait(&word, 0, 0x1, 1000) == -1 && errno == EAGAIN,
        "S13 queue: EAGAIN beats pending interrupt");
  word = 0;
  Check(QueueWait(&word, 0, 0x1, 1000) == -1 && errno == EINTR,
        "S13 queue: interrupt still pending for next wait");
  word = 1;
  gesher_futex_interrupt_request(&cell);
  Check(UlockWait(&word, 0, 1000) == -1 && errno == EAGAIN,
        "S14 ulock: EAGAIN beats pending interrupt");
  word = 0;
  Check(UlockWait(&word, 0, 1000) == -1 && errno == EINTR,
        "S14 ulock: interrupt still pending for next wait");
  gesher_futex_interrupt_attach(nullptr);
}

// S15: acquiring a free PI lock does not consume a pending interrupt.
void TestPiAcquireDoesNotConsume() {
  gesher_futex_interrupt cell = GESHER_FUTEX_INTERRUPT_INIT;
  gesher_futex_interrupt_attach(&cell);
  volatile int word = 0;
  gesher_futex_interrupt_request(&cell);
  Check(PiLock(&word, 1000) == 0, "S15 PI acquire succeeds");
  Check(__atomic_load_n(&cell.requested, __ATOMIC_ACQUIRE) == 1,
        "S15 PI acquire leaves interrupt pending");
  PiUnlock(&word);
  Check(QueueWait(&word, 0, 0x1, 1000) == -1 && errno == EINTR,
        "S15 pending interrupt delivered at next wait");
  gesher_futex_interrupt_attach(nullptr);
}

// S16 (A-1 ulock side): two ulock waiters, one directed interrupt.
void TestTwoUlockWaiters() {
  volatile int word = 0;
  Waiter a, b;
  a.Start([&] { return UlockWait(&word, 0, 3000); });
  b.Start([&] { return UlockWait(&word, 0, 3000); });
  Check(WaitFor([&] { return UlockSleepers(&word) == 2; }), "S16 two ulock sleepers");
  gesher_futex_interrupt_request(&a.cell);
  a.Join();
  b.Join();
  Check(a.rc == -1 && a.err == EINTR, "S16 directed ulock waiter gets EINTR");
  Check(b.rc == 0, "S16 co-waiter sees spurious wake (legal), not EINTR");
}

// S17: plain FUTEX_WAKE never wakes a PI waiter.
void TestPlainWakeSkipsPi() {
  volatile int word = 0;
  PiLock(&word, 1000);
  Waiter w;
  w.Start([&] { return PiLock(&word, 3000); });
  WaitFor([&] { return w.Published(); });
  Wake(&word, INT_MAX);
  SleepMs(100);
  Check(!w.done.load(), "S17 plain wake skips PI waiter");
  PiUnlock(&word);
  w.Join();
  Check(w.rc == 0, "S17 PI waiter acquires on unlock");
  Check((word & FUTEX_TID_MASK) == w.tid.load(), "S17 word holds waiter tid");
}

// S18 (A-3): post-registration recheck, word first. The cell lock is
// held from outside so the waiter blocks inside PublishQueueWait —
// past its entry checks, before its recheck — while the word and the
// requested flag are changed underneath it.
// Holds the waiter's cell lock while it blocks inside PublishQueueWait
// (past its entry checks), applies `mutate`, then releases the lock.
template <typename Mutate>
bool RunBlockedInPublish(Waiter& w, Mutate mutate) {
  WaitFor([&] { return w.started.load(); });
  pthread_mutex_lock(&w.cell.lock);
  w.go.store(true);
  SleepMs(50);  // waiter is now blocked in PublishQueueWait on the cell lock
  bool blocked = w.cell.waiter == nullptr && w.cell.address == nullptr && !w.done.load();
  if (blocked) mutate();
  pthread_mutex_unlock(&w.cell.lock);
  w.Join();
  return blocked;
}

void TestRecheckWordFirstQueue() {
  // 18a: word changed + interrupt pending at recheck -> EAGAIN, flag kept.
  {
    volatile int word = 0;
    Waiter w;
    w.StartGated([&] { return QueueWait(&word, 0, 0x1, 500); });
    bool blocked = RunBlockedInPublish(w, [&] {
      word = 1;
      __atomic_store_n(&w.cell.requested, 1, __ATOMIC_RELEASE);
    });
    Check(blocked, "S18a waiter blocked in publish");
    Check(w.rc == -1 && w.err == EAGAIN, "S18a recheck: word change gives EAGAIN");
    Check(w.Requested() == 1, "S18a recheck: EAGAIN outranks interrupt, flag kept");
  }
  // 18b: interrupt only at recheck -> EINTR.
  {
    volatile int word = 0;
    Waiter w;
    w.StartGated([&] { return QueueWait(&word, 0, 0x1, 500); });
    bool blocked = RunBlockedInPublish(
        w, [&] { __atomic_store_n(&w.cell.requested, 1, __ATOMIC_RELEASE); });
    Check(blocked && w.rc == -1 && w.err == EINTR, "S18b recheck: interrupt gives EINTR");
    Check(w.Requested() == 0, "S18b recheck: flag consumed");
  }
  // 18c: word change only at recheck -> EAGAIN (pre-delta code slept
  // to ETIMEDOUT here; this is the A-3 discriminator).
  {
    volatile int word = 0;
    Waiter w;
    w.StartGated([&] { return QueueWait(&word, 0, 0x1, 500); });
    bool blocked = RunBlockedInPublish(w, [&] { word = 1; });
    Check(blocked && w.rc == -1 && w.err == EAGAIN,
          "S18c recheck: word-only change gives EAGAIN");
  }
}

// S19 (A-3 ulock side): same cell-lock hold against PublishUlockWait.
void TestRecheckWordFirstUlock() {
  volatile int word = 0;
  Waiter w;
  w.StartGated([&] { return UlockWait(&word, 0, 500); });
  bool blocked = RunBlockedInPublish(w, [&] {
    word = 1;
    __atomic_store_n(&w.cell.requested, 1, __ATOMIC_RELEASE);
  });
  Check(blocked && w.rc == -1 && w.err == EAGAIN, "S19 ulock recheck: EAGAIN beats interrupt");
  Check(w.Requested() == 1, "S19 ulock recheck: flag kept after EAGAIN");
}

// S20 (M1 deterministic): ownership granted, interrupt requested
// during the exit path (waiter blocked in UnpublishWait on the cell
// lock) — the exit consumes it at the return boundary, and the next
// wait is not poisoned.
void TestPiOwnershipLeavesFlag() {
  volatile int word = 0;
  PiLock(&word, 1000);
  Waiter w;
  w.Start([&] {
    int result = PiLock(&word, 3000);
    if (result != 0) return result;
    // Owns the lock. The interrupt requested during exit is consumed
    // at this boundary (M1): flag reads 0, next wait times out.
    if (w.Requested() != 0) return -100;
    if (QueueWait(&word, word, 0x1, 200) != -1 || errno != ETIMEDOUT) return -101;
    return PiUnlock(&word);
  });
  Check(WaitFor([&] { return w.Published(); }), "S20 PI waiter published");
  pthread_mutex_lock(&w.cell.lock);
  PiUnlock(&word);  // grants ownership; waiter wakes, erases, blocks in UnpublishWait
  SleepMs(50);
  // Model gesher_futex_interrupt_request racing the exit: it sets
  // `requested` (its QueueWakeInterrupt finds the waiter already
  // erased, so nothing else happens).
  __atomic_store_n(&w.cell.requested, 1, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&w.cell.lock);
  w.Join();
  Check(w.rc == 0, "S20 ownership exit consumes flag; next wait not poisoned");
  Check(word == 0, "S20 lock released at end");
}

// S21: host-signal EINTR through the ulock stub.
void TestHostSignalEintr() {
  volatile int word = 0;
  Waiter w;
  w.Start([&] { return UlockWait(&word, 0, 3000); });
  WaitFor([&] { return UlockSleepers(&word) == 1; });
  InjectEintr(w.thread_id);
  w.Join();
  Check(w.rc == -1 && w.err == EINTR, "S21 host signal interrupts ulock wait with EINTR");
  // F1: with a directed-interrupt flag pending, the explicit EINTR
  // branch must consume it — the next wait must not spuriously EINTR.
  // (The ErrnoFromHost fallback yields the same EINTR but leaves the
  // flag set; only this shape discriminates the two.)
  Waiter w2;
  w2.Start([&] {
    int rc = UlockWait(&word, 0, 3000);
    if (rc != -1 || errno != EINTR) return -200;
    if (w2.Requested() != 0) return -201;
    if (UlockWait(&word, 0, 200) != -1 || errno != ETIMEDOUT) return -202;
    return 0;
  });
  WaitFor([&] { return UlockSleepers(&word) == 1; });
  // Set the flag without waking (a request would wake via ulock and
  // take the consume-first path instead): the host EINTR must be what
  // ends the wait, with the flag still pending at that branch.
  __atomic_store_n(&w2.cell.requested, 1, __ATOMIC_RELEASE);
  InjectEintr(w2.thread_id);
  w2.Join();
  Check(w2.rc == 0, "S21 host EINTR consumes pending flag; next wait not poisoned");
}

// S22: timeout sanity.
void TestTimeout() {
  gesher_futex_interrupt cell = GESHER_FUTEX_INTERRUPT_INIT;
  gesher_futex_interrupt_attach(&cell);
  volatile int word = 0;
  auto start = std::chrono::steady_clock::now();
  int rc = QueueWait(&word, 0, 0x1, 200);
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start)
                     .count();
  Check(rc == -1 && errno == ETIMEDOUT, "S22 queue wait times out");
  Check(elapsed >= 180, "S22 timeout not early");
  gesher_futex_interrupt_attach(nullptr);
}

// S23: wake count semantics.
void TestWakeCount() {
  volatile int word = 0;
  Waiter a, b;
  a.Start([&] { return QueueWait(&word, 0, 0x1, 500); });
  b.Start([&] { return QueueWait(&word, 0, 0x1, 500); });
  WaitFor([&] { return a.Published() && b.Published(); });
  WakeBitset(&word, 1, 0x1);
  a.Join();
  b.Join();
  int zeros = (a.rc == 0) + (b.rc == 0);
  int timeouts = (a.rc == -1 && a.err == ETIMEDOUT) + (b.rc == -1 && b.err == ETIMEDOUT);
  Check(zeros == 1 && timeouts == 1, "S23 wake count 1 wakes exactly one");
}

// S24: FUTEX_CMP_REQUEUE_PI — the timeout slot is val2 (the requeue
// count), not a timespec. Bionic's PI condvar broadcast passes val2 as a
// small integer cast to the timeout pointer; reading it as a deadline
// dereferences that integer, and the shared wait-then-lock path would
// also make the broadcaster wait and take the PI lock itself. The
// waiter must instead be woken and take the PI lock on its own.
void TestCmpRequeuePi() {
  volatile int cond = 0;
  volatile int pi_word = 0;
  Check(PiLock(&pi_word, 1000) == 0, "S24 owner takes PI lock");
  Waiter w;
  w.Start([&] {
    timespec timeout = AbsMs(5000);
    int result = gesher::Futex(&cond, FUTEX_WAIT_REQUEUE_PI, 0, &timeout, &pi_word, 0);
    if (result == 0) {
      gesher::Futex(&pi_word, FUTEX_UNLOCK_PI, 0, nullptr, nullptr, 0);
    }
    return result;
  });
  WaitFor([&] { return w.started.load(); });
  SleepMs(100);
  // val=1 wake, val2=1 requeue (in the timeout slot), val3=0 (cond is 0).
  int rc = gesher::Futex(&cond, FUTEX_CMP_REQUEUE_PI, 1,
                         reinterpret_cast<const timespec*>(static_cast<intptr_t>(1)),
                         &pi_word, 0);
  Check(rc >= 1, "S24 CMP_REQUEUE_PI wakes the waiter");
  SleepMs(50);
  Check(!w.done.load(), "S24 waiter contends for the PI lock itself");
  Check(PiUnlock(&pi_word) == 0, "S24 owner unlocks");
  w.Join();
  Check(w.rc == 0, "S24 waiter acquires PI lock after requeue");
  Check(pi_word == 0, "S24 PI lock released by waiter");
  // Compare mismatch: EAGAIN.
  errno = 0;
  int bad = gesher::Futex(&cond, FUTEX_CMP_REQUEUE_PI, 1,
                          reinterpret_cast<const timespec*>(static_cast<intptr_t>(1)),
                          &pi_word, 7);
  Check(bad == -1 && errno == EAGAIN, "S24 CMP_REQUEUE_PI compare mismatch is EAGAIN");
  // Negative val2: EINVAL, and the slot is never dereferenced.
  errno = 0;
  int neg = gesher::Futex(&cond, FUTEX_CMP_REQUEUE_PI, 1,
                          reinterpret_cast<const timespec*>(static_cast<intptr_t>(-1)),
                          &pi_word, 0);
  Check(neg == -1 && errno == EINVAL, "S24 CMP_REQUEUE_PI negative val2 is EINVAL");
}

}  // namespace

int main() {
  std::thread watchdog([] {
    std::this_thread::sleep_for(std::chrono::seconds(120));
    std::printf("FAIL watchdog: test hung\n");
    std::fflush(stdout);
    _Exit(3);
  });
  watchdog.detach();

  std::printf("futex_eintr_test: TestSignalBeforeWait\n");
  std::fflush(stdout);
  TestSignalBeforeWait();
  std::printf("futex_eintr_test: TestTargetedWake\n");
  std::fflush(stdout);
  TestTargetedWake();
  std::printf("futex_eintr_test: TestRegistrationRace\n");
  std::fflush(stdout);
  TestRegistrationRace();
  std::printf("futex_eintr_test: TestPiInterruptAndTimeout\n");
  std::fflush(stdout);
  TestPiInterruptAndTimeout();
  std::printf("futex_eintr_test: TestPiOwnershipRace\n");
  std::fflush(stdout);
  TestPiOwnershipRace();
  std::printf("futex_eintr_test: TestDetachWindow\n");
  std::fflush(stdout);
  TestDetachWindow();
  std::printf("futex_eintr_test: TestUlockUnpublish\n");
  std::fflush(stdout);
  TestUlockUnpublish();
  std::printf("futex_eintr_test: TestWakeWithoutStore\n");
  std::fflush(stdout);
  TestWakeWithoutStore();
  std::printf("futex_eintr_test: TestEagainPrecedence\n");
  std::fflush(stdout);
  TestEagainPrecedence();
  std::printf("futex_eintr_test: TestPiAcquireDoesNotConsume\n");
  std::fflush(stdout);
  TestPiAcquireDoesNotConsume();
  std::printf("futex_eintr_test: TestTwoUlockWaiters\n");
  std::fflush(stdout);
  TestTwoUlockWaiters();
  std::printf("futex_eintr_test: TestPlainWakeSkipsPi\n");
  std::fflush(stdout);
  TestPlainWakeSkipsPi();
  std::printf("futex_eintr_test: TestRecheckWordFirstQueue\n");
  std::fflush(stdout);
  TestRecheckWordFirstQueue();
  std::printf("futex_eintr_test: TestRecheckWordFirstUlock\n");
  std::fflush(stdout);
  TestRecheckWordFirstUlock();
  std::printf("futex_eintr_test: TestPiOwnershipLeavesFlag\n");
  std::fflush(stdout);
  TestPiOwnershipLeavesFlag();
  std::printf("futex_eintr_test: TestHostSignalEintr\n");
  std::fflush(stdout);
  TestHostSignalEintr();
  std::printf("futex_eintr_test: TestTimeout\n");
  std::fflush(stdout);
  TestTimeout();
  std::printf("futex_eintr_test: TestWakeCount\n");
  std::fflush(stdout);
  TestWakeCount();
  std::printf("futex_eintr_test: TestCmpRequeuePi\n");
  std::fflush(stdout);
  TestCmpRequeuePi();

  std::printf("futex_eintr_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
