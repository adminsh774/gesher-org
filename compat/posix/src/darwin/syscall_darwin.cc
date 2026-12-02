// gesher-base: the syscall() surface on Darwin. Numbers are Linux x86-64
// values (sys/syscall.h); the calls bionic and ART make through syscall()
// are dispatched to the Darwin implementations.
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "../internal.h"

extern "C" int pthread_threadid_np(pthread_t thread, uint64_t* thread_id);
extern "C" int memfd_create(const char* name, unsigned int flags);
#ifndef SYS_sched_yield
#define SYS_sched_yield 24
#endif

namespace gesher {

int Futex(volatile int* addr, int op, int val, const struct timespec* timeout,
          volatile int* addr2, int val3);
int SetRobustList(void* head, size_t length);
int GetRobustList(int pid, void** head, size_t* length);

}  // namespace gesher

extern "C" {

pid_t gettid(void) { return gesher::LinuxTid(); }

long syscall(long number, ...) {
  va_list args;
  va_start(args, number);
  long result = -1;
  switch (number) {
    case SYS_futex: {
      auto addr = va_arg(args, volatile int*);
      int op = va_arg(args, int);
      int val = va_arg(args, int);
      auto timeout = va_arg(args, const struct timespec*);
      auto addr2 = va_arg(args, volatile int*);
      int val3 = va_arg(args, int);
      result = gesher::Futex(addr, op, val, timeout, addr2, val3);
      break;
    }
    case SYS_set_robust_list: {
      auto head = va_arg(args, void*);
      size_t length = va_arg(args, size_t);
      result = gesher::SetRobustList(head, length);
      break;
    }
    case SYS_get_robust_list: {
      int pid = va_arg(args, int);
      auto head = va_arg(args, void**);
      auto length = va_arg(args, size_t*);
      result = gesher::GetRobustList(pid, head, length);
      break;
    }
    case SYS_gettid:
      result = gettid();
      break;
    case SYS_getpid:
      result = getpid();
      break;
    case SYS_memfd_create: {
      auto name = va_arg(args, const char*);
      unsigned int flags = va_arg(args, unsigned int);
      result = memfd_create(name, flags);
      break;
    }
    case SYS_membarrier: {
      int command = va_arg(args, int);
      (void)command;
      __sync_synchronize();
      result = 0;
      break;
    }
    case SYS_sched_yield:
      result = sched_yield();
      break;
    case SYS_tkill: {
      int tid = va_arg(args, int);
      int sig = va_arg(args, int);
      result = gesher::ThreadKill(tid, sig);
      break;
    }
    case SYS_tgkill: {
      int tgid = va_arg(args, int);
      int tid = va_arg(args, int);
      int sig = va_arg(args, int);
      if (tgid != getpid()) {
        errno = ESRCH;
        result = -1;
      } else {
        result = gesher::ThreadKill(tid, sig);
      }
      break;
    }
    case SYS_kill: {
      int pid = va_arg(args, int);
      int sig = va_arg(args, int);
      result = gesher::ProcessKill(pid, sig);
      break;
    }
    case SYS_read: {
      int fd = va_arg(args, int);
      auto buf = va_arg(args, void*);
      size_t count = va_arg(args, size_t);
      result = read(fd, buf, count);
      break;
    }
    case SYS_write: {
      int fd = va_arg(args, int);
      auto buf = va_arg(args, const void*);
      size_t count = va_arg(args, size_t);
      result = write(fd, buf, count);
      break;
    }
    case SYS_mmap: {
      auto addr = va_arg(args, void*);
      size_t length = va_arg(args, size_t);
      int prot = va_arg(args, int);
      int flags = va_arg(args, int);
      int fd = va_arg(args, int);
      off_t offset = va_arg(args, off_t);
      void* mapped = mmap(addr, length, prot, flags, fd, offset);
      result = reinterpret_cast<long>(mapped);
      break;
    }
    case SYS_mprotect: {
      auto addr = va_arg(args, void*);
      size_t length = va_arg(args, size_t);
      int prot = va_arg(args, int);
      result = mprotect(addr, length, prot);
      break;
    }
    case SYS_ioctl: {
      int fd = va_arg(args, int);
      unsigned long request = va_arg(args, unsigned long);
      auto arg = va_arg(args, void*);
      result = ioctl(fd, request, arg);
      break;
    }
    case SYS_madvise: {
      auto addr = va_arg(args, void*);
      size_t length = va_arg(args, size_t);
      int advice = va_arg(args, int);
      result = madvise(addr, length, advice);
      break;
    }
    case SYS_clone: {
      unsigned long flags = va_arg(args, unsigned long);
      void* stack = va_arg(args, void*);
      auto parent_tid = va_arg(args, int*);
      auto child_tid = va_arg(args, int*);
      (void)stack;
      if (flags & CLONE_THREAD) {
        // Threads go through gesher_pthread_create.
        errno = ENOSYS;
        result = -1;
        break;
      }
      pid_t pid = fork();
      if (pid < 0) {
        result = -1;
        break;
      }
      if (pid == 0) {
        if ((flags & CLONE_CHILD_SETTID) && child_tid != nullptr) *child_tid = getpid();
        if ((flags & CLONE_CHILD_CLEARTID) && child_tid != nullptr) {
          gesher::SetClearTid(child_tid);
        }
        result = 0;
        break;
      }
      if ((flags & CLONE_PARENT_SETTID) && parent_tid != nullptr) *parent_tid = pid;
      result = pid;
      break;
    }
    case SYS_clone3: {
      errno = ENOSYS;
      result = -1;
      break;
    }
    case SYS_prctl: {
      int option = va_arg(args, int);
      result = gesher::Prctl(option, args);
      break;
    }
    default:
      errno = ENOSYS;
      result = -1;
      break;
  }
  va_end(args);
  return result;
}

}  // extern "C"
