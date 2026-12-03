// gesher-base: pthread entry points on Darwin. Host pthread does the work;
// these wrappers register threads with the signal layer (mask inheritance,
// robust-list exit processing), keep Linux thread-name semantics, and
// translate the few results whose errno numbering differs.
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#include <map>
#include <mutex>
#include <string>

#include "../internal.h"
#include "host_libc.h"

extern "C" int pthread_threadid_np(pthread_t thread, uint64_t* thread_id);
extern "C" void* pthread_get_stackaddr_np(pthread_t thread);
extern "C" size_t pthread_get_stacksize_np(pthread_t thread);

namespace gesher {

void RegisterThread(pthread_t thread, sigset_t inherited_mask);
void UnregisterThread(pthread_t thread);
sigset_t CurrentMask();
void OnThreadExit();
int ThreadKill(int tid, int sig);

namespace {

std::mutex g_names_mutex;
std::map<pthread_t, std::string> g_names;

struct StartContext {
  void* (*start)(void*) = nullptr;
  void* argument = nullptr;
  sigset_t inherited_mask{};
};

thread_local int* g_clear_tid = nullptr;

void* ThreadMain(void* raw) {
  auto* context = static_cast<StartContext*>(raw);
  RegisterThread(pthread_self(), context->inherited_mask);
  void* (*start)(void*) = context->start;
  void* argument = context->argument;
  delete context;
  void* result = start(argument);
  if (g_clear_tid != nullptr) {
    __atomic_store_n(g_clear_tid, 0, __ATOMIC_RELEASE);
    FutexWake(g_clear_tid, 1);
    g_clear_tid = nullptr;
  }
  OnThreadExit();
  {
    std::lock_guard<std::mutex> lock(g_names_mutex);
    g_names.erase(pthread_self());
  }
  UnregisterThread(pthread_self());
  return result;
}

}  // namespace

void SetClearTid(int* tid_address) { g_clear_tid = tid_address; }

namespace timed_lock {

// Darwin has no timed mutex/rwlock waits. Poll trylock against the
// CLOCK_REALTIME deadline (Linux's timedlock contract), backing off
// briefly between attempts.
bool ValidAbstime(const struct timespec* ts) {
  return ts != nullptr && ts->tv_sec >= 0 && ts->tv_nsec >= 0 && ts->tv_nsec < 1000000000;
}

bool DeadlineReached(const struct timespec* ts) {
  struct timespec now {};
  if (clock_gettime(CLOCK_REALTIME, &now) != 0) return true;
  if (now.tv_sec != ts->tv_sec) return now.tv_sec > ts->tv_sec;
  return now.tv_nsec >= ts->tv_nsec;
}

void Backoff() {
  struct timespec pause {0, 100000};  // 100 us
  nanosleep(&pause, nullptr);
}

template <typename Lock, typename Trylock>
int TimedLock(Lock* lock, const struct timespec* ts, Trylock trylock) {
  if (!ValidAbstime(ts)) return EINVAL;
  for (;;) {
    int result = trylock(lock);
    if (result == 0) return 0;
    int error = ErrnoFromHost(result);
    if (error != EBUSY) return error;
    if (DeadlineReached(ts)) return ETIMEDOUT;
    Backoff();
  }
}

}  // namespace timed_lock

}  // namespace gesher

extern "C" {

// gesher_errno_from_crt is defined once, in errno_darwin.cc (ErrnoFromHost calls it, so a second
// definition here was a duplicate symbol and would recurse).

int gesher_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                          void* (*start)(void*), void* argument) {
  using Fn = int (*)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
  static Fn fn = gesher::host::Resolve<Fn>("pthread_create");
  auto* context = new gesher::StartContext();
  context->start = start;
  context->argument = argument;
  context->inherited_mask = gesher::CurrentMask();
  int result = fn(thread, attr, gesher::ThreadMain, context);
  if (result != 0) {
    delete context;
    return gesher::ErrnoFromHost(result);
  }
  return 0;
}

int gesher_pthread_kill(pthread_t thread, int sig) {
  uint64_t tid = 0;
  if (pthread_threadid_np(thread, &tid) != 0) return ESRCH;
  if (gesher::ThreadKill(static_cast<int>(tid), sig) < 0) return errno;
  return 0;
}

int gesher_pthread_key_create(pthread_key_t* key, void (*destructor)(void*)) {
  using Fn = int (*)(pthread_key_t*, void (*)(void*));
  static Fn fn = gesher::host::Resolve<Fn>("pthread_key_create");
  int result = fn(key, destructor);
  return result == 0 ? 0 : gesher::ErrnoFromHost(result);
}

int gesher_pthread_key_delete(pthread_key_t key) {
  using Fn = int (*)(pthread_key_t);
  static Fn fn = gesher::host::Resolve<Fn>("pthread_key_delete");
  int result = fn(key);
  return result == 0 ? 0 : gesher::ErrnoFromHost(result);
}

int gesher_pthread_setname_np(pthread_t thread, const char* name) {
  if (name == nullptr) return EINVAL;
  if (strlen(name) > 15) return ERANGE;
  {
    std::lock_guard<std::mutex> lock(gesher::g_names_mutex);
    gesher::g_names[thread] = name;
  }
  if (pthread_equal(thread, pthread_self())) {
    using Fn = int (*)(const char*);
    static Fn fn = gesher::host::Resolve<Fn>("pthread_setname_np");
    fn(name);
  }
  return 0;
}

int gesher_pthread_getname_np(pthread_t thread, char* name, size_t len) {
  if (name == nullptr || len < 16) return ERANGE;
  std::lock_guard<std::mutex> lock(gesher::g_names_mutex);
  auto it = gesher::g_names.find(thread);
  if (it == gesher::g_names.end()) {
    name[0] = '\0';
    return 0;
  }
  if (it->second.size() + 1 > len) return ERANGE;
  memcpy(name, it->second.c_str(), it->second.size() + 1);
  return 0;
}

int pthread_getattr_np(pthread_t thread, pthread_attr_t* attr) {
  void* stack_addr = pthread_get_stackaddr_np(thread);
  size_t stack_size = pthread_get_stacksize_np(thread);
  if (stack_addr == nullptr || stack_size == 0) return ESRCH;
  pthread_attr_init(attr);
  void* stack_base = static_cast<char*>(stack_addr) - stack_size;
  pthread_attr_setstack(attr, stack_base, stack_size);
  return 0;
}

int pthread_getcpuclockid(pthread_t, clockid_t* clock_id) {
  // Darwin's per-thread CPU clock reads the calling thread; exact for
  // pthread_self(), as on the Windows backend.
  *clock_id = CLOCK_THREAD_CPUTIME_ID;
  return 0;
}

int pthread_attr_getguardsize(const pthread_attr_t*, size_t* guardsize) {
  *guardsize = 4096;
  return 0;
}

int pthread_attr_setguardsize(pthread_attr_t*, size_t) { return 0; }

int pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void)) {
  using Fn = int (*)(void (*)(void), void (*)(void), void (*)(void));
  static Fn fn = gesher::host::Resolve<Fn>("pthread_atfork");
  int result = fn(prepare, parent, child);
  return result == 0 ? 0 : gesher::ErrnoFromHost(result);
}

int gesher_pthread_mutex_timedlock(pthread_mutex_t* m, const struct timespec* ts) {
  using Fn = int (*)(pthread_mutex_t*);
  static Fn fn = gesher::host::Resolve<Fn>("pthread_mutex_trylock");
  return gesher::timed_lock::TimedLock(m, ts, fn);
}

int gesher_pthread_rwlock_timedrdlock(pthread_rwlock_t* l, const struct timespec* ts) {
  using Fn = int (*)(pthread_rwlock_t*);
  static Fn fn = gesher::host::Resolve<Fn>("pthread_rwlock_tryrdlock");
  return gesher::timed_lock::TimedLock(l, ts, fn);
}

int gesher_pthread_rwlock_timedwrlock(pthread_rwlock_t* l, const struct timespec* ts) {
  using Fn = int (*)(pthread_rwlock_t*);
  static Fn fn = gesher::host::Resolve<Fn>("pthread_rwlock_trywrlock");
  return gesher::timed_lock::TimedLock(l, ts, fn);
}

}  // extern "C"

namespace gesher {
void PthreadForkLock() { g_names_mutex.lock(); }
void PthreadForkUnlock() { g_names_mutex.unlock(); }
// Only the calling thread exists in the child; its name carries over.
void PthreadAfterFork() {
  std::string mine;
  auto it = g_names.find(pthread_self());
  if (it != g_names.end()) mine = it->second;
  g_names.clear();
  if (!mine.empty()) g_names[pthread_self()] = mine;
}
}  // namespace gesher
