#pragma once
#if defined(__APPLE__)
// Darwin's clockid_t is an enum behind its _DARWIN_FEATURE_CLOCK_GETTIME
// block; the guest ABI numbers clocks with plain ints (Linux's values,
// translated in src/darwin/time_darwin.cc). Turn the host block off and
// declare the clock functions here. <sys/cdefs.h> comes first so its
// feature macros are settled before the #undef.
#include <sys/cdefs.h>
#undef _DARWIN_FEATURE_CLOCK_GETTIME
#define _DARWIN_FEATURE_CLOCK_GETTIME 0
#define _CLOCKID_T
typedef int clockid_t;
#endif
#include_next <time.h>

#if defined(__APPLE__)
// Linux clock ids and POSIX timers (src/darwin/time_darwin.cc); Darwin's
// <time.h> numbers its clocks differently and has no timer_create.
#undef CLOCK_REALTIME
#undef CLOCK_MONOTONIC
#undef CLOCK_PROCESS_CPUTIME_ID
#undef CLOCK_THREAD_CPUTIME_ID
#undef CLOCK_MONOTONIC_RAW
#define CLOCK_REALTIME              0
#define CLOCK_MONOTONIC             1
#define CLOCK_PROCESS_CPUTIME_ID    2
#define CLOCK_THREAD_CPUTIME_ID     3
#define CLOCK_MONOTONIC_RAW         4
#define CLOCK_REALTIME_COARSE       5
#define CLOCK_MONOTONIC_COARSE      6
#define CLOCK_BOOTTIME              7
#define CLOCK_REALTIME_ALARM        8
#define CLOCK_BOOTTIME_ALARM        9

#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME 1
#endif

#ifndef GESHER_SIGVAL_DEFINED
#define GESHER_SIGVAL_DEFINED
union sigval {
  int sival_int;
  void* sival_ptr;
};
#endif

// Linux's field order: the interval first, then the initial expiration.
struct itimerspec {
  struct timespec it_interval;
  struct timespec it_value;
};

#ifdef __cplusplus
extern "C" {
#endif

// Darwin numbers these differently (SIGEV_NONE 0, SIGEV_SIGNAL 1); the
// guest ABI is Linux's.
#undef SIGEV_SIGNAL
#undef SIGEV_NONE
#undef SIGEV_THREAD
#undef SIGEV_THREAD_ID
#define SIGEV_SIGNAL 0
#define SIGEV_NONE   1
#define SIGEV_THREAD 2
#define SIGEV_THREAD_ID 4

struct sigevent {
  union sigval sigev_value;
  int sigev_signo;
  int sigev_notify;
  union {
    int _pad[12];
    int _tid;
    struct {
      void (*_function)(union sigval);
      void* _attribute;
    } _sigev_thread;
  } _sigev_un;
};
#define sigev_notify_function _sigev_un._sigev_thread._function
#define sigev_notify_attributes _sigev_un._sigev_thread._attribute
#define sigev_notify_thread_id _sigev_un._tid

typedef void* timer_t;

// The clock functions (src/darwin/time_darwin.cc); Darwin's own block is
// off above, so these are the only declarations.
int clock_gettime(clockid_t clockid, struct timespec* ts);
int clock_getres(clockid_t clockid, struct timespec* res);
int clock_settime(clockid_t clockid, const struct timespec* ts);
int clock_nanosleep(clockid_t clockid, int flags, const struct timespec* req,
                    struct timespec* rem);

int timer_create(clockid_t clockid, struct sigevent* sevp, timer_t* timerid);
int timer_settime(timer_t timerid, int flags, const struct itimerspec* value,
                  struct itimerspec* old_value);
int timer_gettime(timer_t timerid, struct itimerspec* value);
int timer_getoverrun(timer_t timerid);
int timer_delete(timer_t timerid);

#ifdef __cplusplus
}
#endif
#endif  // defined(__APPLE__)
