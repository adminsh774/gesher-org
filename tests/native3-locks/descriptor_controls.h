// CI-only controls of DescriptorFcntlWait (public F_SETLKW's implementation)
// when the registry fails to withdraw or publish a queued request.
#pragma once
#include "../../compat/posix/src/record_lock_descriptors.h"
#include "../../compat/posix/src/record_lock_test_hooks.h"
#include "cleanup_controls.h"
#include <atomic>

namespace descriptor_controls {
using cleanup_controls::Require;

// Waiting requests this process has queued on the file.
inline int Queued(const locks::PreparedOperation& prepared) {
  locks::Registry observer; locks::RegistryState* state = nullptr;
  Require(observer.Open() == 0 && observer.Begin(&state, 1000) == 0, "observe registry");
  int count = 0;
  for (size_t i = 0; i < state->wait_count; ++i)
    if (state->waits[i].thread.process.pid == GetCurrentProcessId() &&
        state->waits[i].requested.file == prepared.file) ++count;
  observer.Unlock();
  return count;
}

// Counts the handler runs; a handler that returns nonzero restarts the wait.
inline int Restart(void* context) {
  static_cast<std::atomic<int>*>(context)->fetch_add(1);
  return 1;
}

// interrupt-begin / interrupt-commit: a signal arrives (with SA_RESTART
// handlers) and withdrawing the queued request fails in Begin / Commit.
// main-commit: the holder unlocks and publishing the acquisition fails in
// Commit. Either way the call fails with that error, runs no handler and the
// exit path's retry removes the request while the waiting thread is alive
// (a live thread's request is never pruned).
inline int Run(int fd, const char* path, const locks::PreparedOperation& prepared, const char* mode) {
  const bool signalled = std::strncmp(mode, "interrupt-", 10) == 0;
  const bool begin = std::strstr(mode, "begin") != nullptr;
  struct flock lock{}; lock.l_type = F_WRLCK; lock.l_whence = SEEK_SET; lock.l_len = 1;
  // Another open file description of this process holds the byte: OFD and
  // classic locks conflict, also within one process.
  const int holder = open(path, O_RDWR);
  Require(holder >= 0 && fcntl(holder, F_OFD_SETLK, &lock) == 0, "hold the byte through another description");
  locks::WaitTestHooks hooks;
  hooks.fail_begin = begin; hooks.fail_commit = !begin; hooks.failure_limit = 1;
  volatile long interrupt = 0;
  std::atomic<int> restarts{0}, result{-2}, error{0};
  HANDLE returned = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Require(returned && release, "create thread lifetime controls");
  std::thread waiter([&] {
    locks::wait_test_hooks = &hooks;
    struct flock request = lock;
    errno = 0;
    const int r = locks::DescriptorFcntlWait(fd, 7, &request, &interrupt, Restart, &restarts);
    error.store(errno);
    result.store(r, std::memory_order_release);
    Require(SetEvent(returned), "publish actual return");
    Require(WaitForSingleObject(release, 15000) == WAIT_OBJECT_0, "waiter release within bound");
    locks::wait_test_hooks = nullptr;
  });
  const ULONGLONG deadline = GetTickCount64() + 3000;
  while (Queued(prepared) != 1 && GetTickCount64() < deadline) Sleep(1);
  Require(Queued(prepared) == 1, "the request is queued before the failure is armed");
  {
    // The waiter reads the hooks inside its registry transactions: arm them
    // under the registry mutex.
    locks::Registry gate; locks::RegistryState* state = nullptr;
    Require(gate.Open() == 0 && gate.Begin(&state, 1000) == 0, "arm under the registry mutex");
    hooks.cleanup = true;
    gate.Unlock();
  }
  struct flock unlock = lock; unlock.l_type = F_UNLCK;
  if (signalled) InterlockedExchange(&interrupt, 1);
  else Require(fcntl(holder, F_OFD_SETLK, &unlock) == 0, "the holder unlocks");
  Require(WaitForSingleObject(returned, 6000) == WAIT_OBJECT_0, "actual finite return");
  const int value = result.load(std::memory_order_acquire);
  const int queued = Queued(prepared);
  // No acquisition was published either: a third description gets the byte.
  if (signalled) Require(fcntl(holder, F_OFD_SETLK, &unlock) == 0, "the holder unlocks");
  const int probe = open(path, O_RDWR);
  Require(probe >= 0, "open probe description");
  const int published = fcntl(probe, F_OFD_SETLK, &lock) != 0;
  Require(close(probe) == 0 && close(holder) == 0, "close descriptions");
  Require(SetEvent(release), "release the waiting thread");
  waiter.join();
  cleanup_controls::Close(returned); cleanup_controls::Close(release);
  std::printf("DESCRIPTOR_CONTROL mode=%s result=%d errno=%d restarts=%d begin_failures=%u commit_failures=%u "
              "queued=%d lock_published=%d\n", mode, value, error.load(), restarts.load(), hooks.begin_failures,
              hooks.commit_failures, queued, published);
  std::fflush(stdout);
  return 0;
}
}  // namespace descriptor_controls
