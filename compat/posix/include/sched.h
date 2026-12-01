// gesher-base: Linux additions to <sched.h>.
#pragma once

#include_next <sched.h>

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CLONE_VM      0x00000100
#define CLONE_FS      0x00000200
#define CLONE_FILES   0x00000400
#define CLONE_SIGHAND 0x00000800
#define CLONE_THREAD  0x00010000
#define CLONE_NEWNS   0x00020000

#if defined(_WIN32) || defined(__APPLE__)
// The host has no cpu_set_t (mingw, Darwin); gesher-base provides Linux's.
// (glibc provides its own, so the block is off there.)
#define CPU_SETSIZE 1024
typedef struct {
  unsigned long long __bits[CPU_SETSIZE / 64];
} cpu_set_t;

#define CPU_ZERO(set) __builtin_memset((set), 0, sizeof(cpu_set_t))
#define CPU_SET(cpu, set) ((set)->__bits[(cpu) / 64] |= 1ULL << ((cpu) % 64))
#define CPU_CLR(cpu, set) ((set)->__bits[(cpu) / 64] &= ~(1ULL << ((cpu) % 64)))
#define CPU_ISSET(cpu, set) (((set)->__bits[(cpu) / 64] >> ((cpu) % 64)) & 1)
#define CPU_COUNT(set) gesher_cpu_count(set)
#define __GESHER_CPU_OP(dst, a, b, op)                           \
  do {                                                           \
    for (unsigned __i = 0; __i < CPU_SETSIZE / 64; ++__i) {      \
      (dst)->__bits[__i] = (a)->__bits[__i] op (b)->__bits[__i]; \
    }                                                            \
  } while (0)
#define CPU_AND(dst, a, b) __GESHER_CPU_OP(dst, a, b, &)
#define CPU_OR(dst, a, b) __GESHER_CPU_OP(dst, a, b, |)
#define CPU_XOR(dst, a, b) __GESHER_CPU_OP(dst, a, b, ^)
#define CPU_EQUAL(a, b) (__builtin_memcmp((a), (b), sizeof(cpu_set_t)) == 0)

int gesher_cpu_count(const cpu_set_t* set);
int sched_getcpu(void);
int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t* set);
int sched_getaffinity(pid_t pid, size_t size, cpu_set_t* set);
int unshare(int flags);
int sched_getparam(pid_t pid, struct sched_param* param);
int sched_setparam(pid_t pid, const struct sched_param* param);
#endif

#ifdef __cplusplus
}
#endif
