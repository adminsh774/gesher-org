#include <sys/syscall.h>
#include <gesher/clocks.h>
#define FUTEX_TEST_CLOCK_GETTIME gesher::AndroidClockGettime
#include "futex_contract_test.inc"
#include "futex_pi_contract_test.inc"
#include "futex_contention_benchmark.h"
#include <atomic>
#include <fcntl.h>
#include <sys/mman.h>
#include <vector>
static long invoke(volatile int* a,int op,int n,const timespec* t,volatile int* b,int m) {
  return syscall(SYS_futex,a,op,n,t,b,m);
}

// A word in a file-backed shared mapping is a shared futex key: its waiters
// queue in a table shared between processes, which has a fixed number of
// slots. Linux has no limit on waiters, so more threads than slots must all
// wait and all return when the word changes and is woken.
namespace {
constexpr int kSharedWaiters = 300;  // more than the queue's 256 slots
volatile int* shared_word;
std::atomic<int> shared_entered{0}, shared_woken{0}, shared_changed{0}, shared_failed{0};
std::atomic<int> shared_first_error{0};
void* SharedWaiter(void*) {
  const timespec timeout{30, 0};
  ++shared_entered;
  const long result = syscall(SYS_futex, shared_word, FUTEX_WAIT, 0, &timeout, nullptr, 0);
  if (result == 0) ++shared_woken;
  else if (errno == EAGAIN) ++shared_changed;  // compared after the word changed
  else {
    int expected = 0;
    shared_first_error.compare_exchange_strong(expected, errno);
    ++shared_failed;
  }
  return nullptr;
}
int SharedQueueOverflow() {
  const char* path = "futex-shared-queue.tmp";
  int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (fd < 0 || ftruncate(fd, 4096) != 0) {
    printf("FAIL shared futex file (errno %d)\n", errno);
    return 1;
  }
  void* view = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (view == MAP_FAILED) {
    printf("FAIL shared futex mapping (errno %d)\n", errno);
    return 1;
  }
  shared_word = static_cast<volatile int*>(view);
  *shared_word = 0;
  std::vector<pthread_t> threads(kSharedWaiters);
  int started = 0;
  for (; started != kSharedWaiters; ++started) {
    if (pthread_create(&threads[started], nullptr, SharedWaiter, nullptr) != 0) break;
  }
  // Let every thread reach its wait: queued in a slot, or waiting for one.
  for (int retry = 0; retry != 5000 && shared_entered.load() != started; ++retry) usleep(1000);
  usleep(500000);
  const int early = shared_woken.load() + shared_changed.load() + shared_failed.load();
  *shared_word = 1;
  const long woken = syscall(SYS_futex, shared_word, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  for (int i = 0; i != started; ++i) pthread_join(threads[i], nullptr);
  munmap(view, 4096);
  close(fd);
  unlink(path);
  const bool ok = started == kSharedWaiters && early == 0 && shared_failed.load() == 0 &&
      woken > 0 && shared_woken.load() == woken &&
      shared_woken.load() + shared_changed.load() == kSharedWaiters;
  printf("%s shared futex: %d waiters on one file-backed word, %d returned early, %ld woken, "
              "%d saw the changed word, %d failed (first errno %d)\n", ok ? "PASS" : "FAIL",
              started, early, woken, shared_changed.load(), shared_failed.load(),
              shared_first_error.load());
  return ok ? 0 : 1;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && !std::strcmp(argv[1],"--benchmark")) return futex_contention_benchmark(invoke);
  if (argc != 1) return 2;
  if (SharedQueueOverflow() != 0) return 1;
  futex_extra_run = futex_pi_robust_run;
  return futex_run(invoke,invoke,1);
}
