// gesher-base: <sys/prctl.h>. PR_SET_NAME/PR_GET_NAME name the calling
// thread; the dumpable, no-new-privs and bounding-set options report what a
// process without capabilities would; other options fail with EINVAL.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define PR_SET_PDEATHSIG  1
#define PR_GET_PDEATHSIG  2
#define PR_GET_DUMPABLE   3
#define PR_SET_DUMPABLE   4
#define PR_SET_NAME       15
#define PR_GET_NAME       16
#define PR_CAPBSET_READ   23
#define PR_CAPBSET_DROP   24
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39
#define PR_SET_TID_ADDRESS 0x53564d40
#define PR_GET_TID_ADDRESS 57
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#define PR_SET_TIMERSLACK 29
#define PR_GET_TIMERSLACK 30
#define PR_SET_TSC 26
#define PR_GET_TSC 25
#define PR_TSC_ENABLE 1
#define PR_TSC_SIGSEGV 2
#define PR_GET_SECCOMP 21
#define PR_SET_SECCOMP 22
#define PR_MCE_KILL 33
#define PR_MCE_KILL_GET 34
#define PR_SET_MM 35
#define PR_GET_NAME 16
#define PR_SET_DUMPABLE 4
#define PR_SET_VMA        0x53564d41
#define PR_SET_PTRACER    0x59616d61  /* Yama */
#define PR_SET_PTRACER_ANY ((unsigned long)-1)
#define PR_SET_VMA_ANON_NAME 0

int prctl(int option, ...);

#ifdef __cplusplus
}
#endif
