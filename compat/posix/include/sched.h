// gesher-base: Linux additions to <sched.h>.
#pragma once

#include_next <sched.h>

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

// Scheduling policies with Linux's values (Darwin numbers SCHED_OTHER 1
// and has no BATCH/IDLE/DEADLINE).
#undef SCHED_OTHER
#undef SCHED_FIFO
#undef SCHED_RR
#define SCHED_OTHER    0
#define SCHED_FIFO     1
#define SCHED_RR       2
#define SCHED_BATCH    3
#define SCHED_IDLE     5
#define SCHED_DEADLINE 6

#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_NEWNS          0x00020000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED       0x00400000
#define CLONE_UNTRACED       0x00800000
#define CLONE_CHILD_SETTID   0x01000000
#define CLONE_NEWUTS         0x04000000
#define CLONE_NEWIPC         0x08000000
#define CLONE_NEWUSER        0x10000000
#define CLONE_NEWPID         0x20000000
#define CLONE_NEWNET         0x40000000
#define CLONE_IO             0x80000000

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
