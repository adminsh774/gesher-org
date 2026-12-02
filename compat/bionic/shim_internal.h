// gesher bionic shim: what the shim's files share.
#pragma once

#include "abi_types.h"
#include <gesher/arm64_va_list.h>
#include <gesher/symbol_table.h>

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#include <atomic>
#include <cstring>

#include <string>
#include <unordered_map>

struct gesher_futex_interrupt;  // <gesher/futex_interrupt.h>

namespace gesher::bionic {

// bionic's semaphore bound, shared by enforcement and _SC_SEM_VALUE_MAX.
inline constexpr uint32_t kSemValueMax = 0x3fffffff;

// --- the System V va_list -------------------------------------------------

struct SysvVaList {
  uint32_t gp_offset;  // 0..48: next general-purpose register in the save area
  uint32_t fp_offset;  // 48..176: next xmm register in the save area
  uint8_t* overflow_arg_area;
  uint8_t* reg_save_area;
};
static_assert(sizeof(SysvVaList) == 24);

inline bool IsArm64VaList(const SysvVaList* ap) {
  return (ap->gp_offset & abi::kArm64VaTagMask) == abi::kArm64VaTag;
}

inline uint64_t NextGp(SysvVaList* ap) {
  uint64_t v;
  if (IsArm64VaList(ap)) {
    uint32_t offset = ap->gp_offset & abi::kArm64VaOffsetMask;
    if (offset < abi::kArm64VaGpBytes) {
      const auto* registers = reinterpret_cast<const abi::Arm64VaRegisters*>(ap->reg_save_area);
      std::memcpy(&v, registers->gp_top - (abi::kArm64VaGpBytes - offset), 8);
      ap->gp_offset += 8;
      return v;
    }
    std::memcpy(&v, ap->overflow_arg_area, 8);
    ap->overflow_arg_area += 8;
    return v;
  }
  if (ap->gp_offset < 48) {
    std::memcpy(&v, ap->reg_save_area + ap->gp_offset, 8);
    ap->gp_offset += 8;
  } else {
    std::memcpy(&v, ap->overflow_arg_area, 8);
    ap->overflow_arg_area += 8;
  }
  return v;
}

// Both ordinary double and the existing binary128-to-double formatter use
// this source selection. A 16-byte stack value retains its required alignment.
inline const uint8_t* NextFpArea(SysvVaList* ap, size_t size) {
  if (IsArm64VaList(ap)) {
    uint32_t offset = ap->fp_offset & abi::kArm64VaOffsetMask;
    if (offset < abi::kArm64VaFpBytes) {
      const auto* registers = reinterpret_cast<const abi::Arm64VaRegisters*>(ap->reg_save_area);
      ap->fp_offset += 16;
      return registers->fp_top - (abi::kArm64VaFpBytes - offset);
    }
  } else if (ap->fp_offset < 176) {
    const uint8_t* source = ap->reg_save_area + ap->fp_offset;
    ap->fp_offset += 16;
    return source;
  }
  auto source = reinterpret_cast<uintptr_t>(ap->overflow_arg_area);
  if (size == 16) source = (source + 15) & ~uintptr_t{15};
  ap->overflow_arg_area = reinterpret_cast<uint8_t*>(source + size);
  return reinterpret_cast<const uint8_t*>(source);
}

inline double NextFp(SysvVaList* ap) {
  double v;
  std::memcpy(&v, NextFpArea(ap, 8), 8);
  return v;
}

// --- the guest's AAPCS64 va_list (Darwin) ----------------------------------
//
// On Darwin the guest is native arm64 code and there is no translator to
// convert its va_list, so a va_list form receives the guest's own
// __va_list: the next GP argument is at gr_top + gr_offs (8-byte slots,
// gr_offs in [-64, 0)), the next FP argument at vr_top + vr_offs (16-byte
// slots, vr_offs in [-128, 0)), and overflow arguments at stack. Converting
// to the tagged SysvVaList above is lossless (the arm64 mode of NextGp /
// NextFpArea walks exactly this layout), so every va_list form converts at
// entry and the formatting code is shared. Consuming the converted copy
// does not move the guest's cursor, matching the translator's by-value
// copies on Windows.

struct Aapcs64VaList {
  const uint8_t* stack;
  const uint8_t* gr_top;
  const uint8_t* vr_top;
  int32_t gr_offs;
  int32_t vr_offs;
};

// The va_list a guest passes to a va_list form.
#if defined(__APPLE__)
using VaListArg = Aapcs64VaList;
#else
using VaListArg = SysvVaList;
#endif

inline SysvVaList* ToSysvVaList(const Aapcs64VaList* guest, SysvVaList* out,
                                abi::Arm64VaRegisters* regs) {
  regs->gp_top = guest->gr_top;
  regs->fp_top = guest->vr_top;
  out->gp_offset = abi::kArm64VaTag | static_cast<uint32_t>(guest->gr_offs + 64);
  out->fp_offset = abi::kArm64VaTag | static_cast<uint32_t>(guest->vr_offs + 128);
  out->overflow_arg_area = const_cast<uint8_t*>(guest->stack);
  out->reg_save_area = reinterpret_cast<uint8_t*>(regs);
  return out;
}
inline SysvVaList* ToSysvVaList(SysvVaList* ap, SysvVaList*, abi::Arm64VaRegisters*) {
  return ap;
}

// At the top of every va_list form: `SysvVaList* ap` walks the arguments
// on every platform. The storage lives in the caller's frame, so copies of
// the list (va_copy-style second passes) share the register metadata.
#define GESHER_VA_PROLOGUE(ap_in)                                       \
  gesher::bionic::SysvVaList sysv_va_storage;                           \
  gesher::abi::Arm64VaRegisters va_regs_storage;                        \
  gesher::bionic::SysvVaList* ap =                                      \
      gesher::bionic::ToSysvVaList(ap_in, &sysv_va_storage, &va_regs_storage)

// A trampoline for a variadic function with K fixed integer/pointer
// arguments: save rdi..r9 and xmm0-7 as a System V register save area at
// 0(%rsp), build the va_list at 176(%rsp) (gp_offset = 8*K, fp_offset = 48,
// overflow_arg_area = the caller's stack arguments, reg_save_area = %rsp), pass
// its address as argument K+1 (in REG) and call the va_list form. The fixed
// arguments are still in their registers. 216 bytes keep %rsp 16-aligned for
// the call and the movaps.
#if defined(__x86_64__)
#define GESHER_VA_TRAMPOLINE(NAME, TARGET, GP_OFFSET, REG) \
  ".globl " NAME "\n"                                      \
  ".p2align 4\n" NAME ":\n"                                \
  "  subq $216, %rsp\n"                                    \
  "  movq %rdi, 0(%rsp)\n"                                 \
  "  movq %rsi, 8(%rsp)\n"                                 \
  "  movq %rdx, 16(%rsp)\n"                                \
  "  movq %rcx, 24(%rsp)\n"                                \
  "  movq %r8, 32(%rsp)\n"                                 \
  "  movq %r9, 40(%rsp)\n"                                 \
  "  movaps %xmm0, 48(%rsp)\n"                             \
  "  movaps %xmm1, 64(%rsp)\n"                             \
  "  movaps %xmm2, 80(%rsp)\n"                             \
  "  movaps %xmm3, 96(%rsp)\n"                             \
  "  movaps %xmm4, 112(%rsp)\n"                            \
  "  movaps %xmm5, 128(%rsp)\n"                            \
  "  movaps %xmm6, 144(%rsp)\n"                            \
  "  movaps %xmm7, 160(%rsp)\n"                            \
  "  movl $" GP_OFFSET ", 176(%rsp)\n"                     \
  "  movl $48, 180(%rsp)\n"                                \
  "  leaq 224(%rsp), %rax\n"                               \
  "  movq %rax, 184(%rsp)\n"                               \
  "  movq %rsp, 192(%rsp)\n"                               \
  "  leaq 176(%rsp), " REG "\n"                            \
  "  call " TARGET "\n"                                    \
  "  addq $216, %rsp\n"                                    \
  "  ret\n"
#elif defined(__aarch64__)
#define GESHER_VA_TRAMPOLINE(NAME, TARGET, GP_OFFSET, REG) \
  ".globl " NAME "\n"                                      \
  ".p2align 4\n" NAME ":\n"                                \
  "  b " TARGET "\n"
#endif

#if defined(__APPLE__) && defined(__aarch64__)
// The AAPCS64 trampoline: the guest calls with the AAPCS64 variadic
// convention (arguments in x0-x7/v0-v7, then the stack). Save both banks,
// build the guest's __va_list over them at sp+208 (stack = the caller's
// sp, gr_top/vr_top one past the saved banks, GR_OFFS = -64 + 8 * fixed
// GP arguments, VR_OFFS = -128 + 16 * fixed FP arguments), pass its
// address in REG (the GP register after the fixed arguments) and call the
// va_list form. The fixed arguments stay in their registers; x8 (the
// indirect result register) is untouched; the return value passes through.
// Mach-O prefixes the symbols with an underscore. The 240-byte frame is
// 16-aligned: x29/x30, x0-x7, q0-q7, then the 32-byte __va_list.
#define GESHER_VA_TRAMPOLINE_AAPCS64(NAME, TARGET, GR_OFFS, VR_OFFS, REG) \
  ".globl _" NAME "\n"                                                     \
  ".p2align 4\n" "_" NAME ":\n"                                            \
  "  stp x29, x30, [sp, #-240]!\n"                                         \
  "  mov x29, sp\n"                                                        \
  "  stp x0, x1, [sp, #16]\n"                                              \
  "  stp x2, x3, [sp, #32]\n"                                              \
  "  stp x4, x5, [sp, #48]\n"                                              \
  "  stp x6, x7, [sp, #64]\n"                                              \
  "  stp q0, q1, [sp, #80]\n"                                              \
  "  stp q2, q3, [sp, #112]\n"                                             \
  "  stp q4, q5, [sp, #144]\n"                                             \
  "  stp q6, q7, [sp, #176]\n"                                             \
  "  add x9, sp, #240\n"                                                   \
  "  str x9, [sp, #208]\n"                                                 \
  "  add x9, sp, #80\n"                                                    \
  "  str x9, [sp, #216]\n"                                                 \
  "  add x9, sp, #208\n"                                                   \
  "  str x9, [sp, #224]\n"                                                 \
  "  mov w9, #" GR_OFFS "\n"                                               \
  "  str w9, [sp, #232]\n"                                                 \
  "  mov w9, #" VR_OFFS "\n"                                               \
  "  str w9, [sp, #236]\n"                                                 \
  "  add " REG ", sp, #208\n"                                              \
  "  bl _" TARGET "\n"                                                     \
  "  ldp x29, x30, [sp], #240\n"                                           \
  "  ret\n"
#endif

// Symbol name -> address of the System V entry point (or data object).
using SymbolTable = gesher::SymbolTable;

// Each part of the shim adds its symbols.
void RegisterLibc(SymbolTable& table);     // shim.cc
void RegisterStdio(SymbolTable& table);    // stdio_bionic.cc
void RegisterPthread(SymbolTable& table);  // pthread_bionic.cc
void RegisterLocale(SymbolTable& table);   // locale_bionic.cc
void RegisterPosix(SymbolTable& table);    // posix_bionic.cc
void RegisterDnsWire(SymbolTable& table); // dns_wire.cc
void RegisterSocket(SymbolTable& table);   // socket_bionic.cc
void RegisterSignal(SymbolTable& table);   // signal_bionic.cc
void RegisterTime(SymbolTable& table);     // time_bionic.cc
// libstdc++.so: operator new/delete, static-local guards, __cxa_pure_virtual.
void RegisterCxx(SymbolTable& table);      // cxx_bionic.cc
// x86-64 Linux numeric timerfd syscalls share the libc exports' implementation.
bool DispatchTimerfdSyscall(int64_t nr, int64_t a1, int64_t a2, int64_t a3, int64_t a4,
                           int64_t* result);
// The raw system call table and the POSIX regex functions.
void RegisterSyscall(SymbolTable& table);  // syscall_bionic.cc
// ptrace between Gesher processes (ADR 0093).
void RegisterPtrace(SymbolTable& table);  // ptrace_bionic.cc
// wait4's hook for this process's tracees (ptrace_bionic.cc): a stop or exit
// of a tracee `pid` selects (any for -1/0) as a Linux status word, returning
// its pid; 0 if none is ready. `*matched` says whether `pid` selects any
// tracee. An exit of a tracee that is also this process's child is left to the
// child's own wait (`is_child`).
int PtraceWaitPoll(int pid, int options, int* status, bool* matched, bool (*is_child)(int));
// In a forked child, with the fork set held: it traces none of the parent's
// tracees (ADR 0092, 0093).
void PtraceForkChild();
// A raw x86-64 Linux system call, as the kernel takes it: the shim function
// that does the same, and the kernel's result or -errno. The ELF loader's
// handler for `syscall` instructions in loaded code (ADR 0084), and
// syscall(2)'s for numbers it has no special case for. syscall_bionic.cc.
int64_t RawSyscallX64(int64_t nr, const int64_t args[6]);
// Last: exec/spawn/wait and unsupported fork/vfork entry points.
void RegisterProcess(SymbolTable& table);  // process_bionic.cc
// RLIMIT_NOFILE and RLIMIT_FSIZE over the table's descriptor and write
// entries (resource_limits_bionic.cc); RegisterProcess calls it last.
void WrapResourceLimits(SymbolTable& table);

// kill() of another pid: the shim's own children (also those that exited
// before exec), else gesher-base's mailbox (process_bionic.cc).
int KillOtherProcess(int pid, int sig);

// A signal from outside the program's threads: another process (through
// gesher-base's mailbox) or a child's exit (SIGCHLD, `code` CLD_*, `status`
// si_status). `owned`: SIG_DFL is the shim's to act on; else such a signal
// is left to gesher-base (returns false). signal_bionic.cc.
bool DeliverExternalSignal(int sig, int sender_pid, int code, int status, bool owned);

// Sleeps `ms`, or less if a signal this thread does not block arrives (its
// handler has run then); returns true if interrupted, with what was left.
// A nonzero error reports unavailable delivery/registration, never completion.
bool InterruptibleSleep(uint32_t ms, uint32_t* left_ms, int* error);

// A blocking call's wait (wait4): up to `ms`, running the handlers of signals
// that arrive. 0, or EINTR when a handler without SA_RESTART ran (one with
// SA_RESTART returns 0: the call restarts), or a delivery error.
// A wait also ends when its owner publishes a changed generation. A zero
// timeout waits indefinitely. Wake publishers must hold no signal-state lock.
int InterruptibleWaitPoint(uint32_t ms, const std::atomic<uint64_t>& generation,
                           uint64_t observed);
void NotifyInterruptibleWaiters();
void ChildWaitStateChanged();

// As above, observing an interruption before delivering its handlers. The
// observer is an internal host callback, never loaded application code; it
// runs without the signal-state lock and must only record the wake instant.
bool InterruptibleSleepObserved(uint32_t ms, void (*observe)(void*), void* context, int* error);
// Absolute Android BOOTTIME deadline. Resume notification wakes the signal
// transport to recheck it; returns 0, EINTR, or a registration error number.
int InterruptibleBoottimeSleepObserved(int64_t deadline, void (*observe)(void*), void* context);

// Runs the handlers of signals sent to this thread that it no longer blocks
// (signal_bionic.cc). Called where Linux would deliver them: blocking waits
// and sleeps, and wherever the signal mask is lowered. Cheap when none are
// pending.
void DeliverPendingSignals();
// Waits a signal directed at the calling thread (pthread_kill, tgkill,
// tkill from another thread) interrupts, as Linux interrupts a blocked futex:
// AttachSignalInterrupt makes the thread's futex waits through ::syscall end
// with EINTR then (nullptr if the thread has no signal state; Detach undoes
// it); DeliverAfterInterrupt runs the deliverable signals and says which
// handlers ran (kNoHandler, kHandlersRestart: all with SA_RESTART,
// kHandlersWithoutRestart: one without).
// InterruptibleAddressWait is WaitOnAddress (true: woken, false: timed out)
// that also wakes, after running the signals, for such a signal.
::gesher_futex_interrupt* AttachSignalInterrupt();
void DetachSignalInterrupt();
constexpr int kNoHandler = 0, kHandlersRestart = 1, kHandlersWithoutRestart = 2;
int DeliverAfterInterrupt();
// fcntl F_SETLKW/F_OFD_SETLKW (extra_sys_bionic.cc, roadmap N36): waits for
// the lock; a signal directed at the thread runs its handler and the wait
// restarts if every handler that ran has SA_RESTART, else fails with EINTR.
int BlockingRecordLock(int fd, int command, void* lock);
bool InterruptibleAddressWait(volatile void* address, const void* compare, size_t size,
                              unsigned long ms);

// fork for translated arm64 code (process_bionic.cc, ADR 0092). The locks are
// in gesher-base's fork set (gesher/fork.h); in the child, while they are
// still held, each part drops what belonged to the parent's other threads.
// pthread_bionic.cc: the thread registry and pthread_atfork handlers.
int RegisterAtfork(void* prepare, void* parent, void* child);
void RunAtforkPrepare();
void RunAtforkParent();
void RunAtforkChild();
void PthreadForkPrepare();  // before the fork set is taken
void PthreadForkChild();
// Whether no thread the program made (pthread_create) runs besides the caller.
bool OnlyProgramThread();
// signal_bionic.cc: per-thread signal state and the shim's signal thread.
void SignalForkChild();
// Whether the loaded program is the whole process (gesher-exec), not a guest
// of ART's (signal_bionic.cc, InstallSignalHook).
bool SignalsAuthoritative();
// Whether children are reaped at their exit: SIGCHLD is SIG_IGN or its
// action has SA_NOCLDWAIT (signal_bionic.cc).
bool ChildrenAutoReaped();

// bionic's pthread_t of the calling thread (pthread_bionic.cc).
uint64_t PthreadSelfId();
// Retains a known live kernel thread object for the signal queue. The caller
// closes the returned handle; an arbitrary or retired pthread id is ESRCH.
int PthreadSignalTarget(uint64_t thread, void** handle);
int PthreadSetName(uint64_t thread, const char* name);
int PthreadGetName(uint64_t thread, char* name, size_t size);
int PthreadCpuClock(uint64_t thread, int* clock_id);
int ReadPthreadCpuClock(int clock_id, int64_t* nanos);

// Close a Bionic stream and retire its orientation and wide I/O state.
int CloseBionicStream(FILE* stream);
int CloseBionicStream(FILE* stream, int* retired);

// IEEE binary128 (bionic's x86-64 long double) from a double, as 16 bytes.
void DoubleToBinary128(double d, void* out);

// Linux errno values the shim returns where the CRT's numbering differs
// (gesher-base's <errno.h> already uses Linux's; these are for clarity).
constexpr int kEPERM = 1;
constexpr int kENOENT = 2;
constexpr int kEINTR = 4;
constexpr int kEBADF = 9;
constexpr int kEFAULT = 14;
constexpr int kENOTDIR = 20;
constexpr int kERANGE = 34;
constexpr int kEOPNOTSUPP = 95;
constexpr int kESRCH = 3;
constexpr int kEAGAIN = 11;
constexpr int kENOMEM = 12;
constexpr int kEBUSY = 16;
constexpr int kEINVAL = 22;
constexpr int kEDEADLK = 35;
constexpr int kENOSYS = 38;
constexpr int kETIMEDOUT = 110;

// A Linux struct timespec as the .so lays it out (64-bit tv_nsec).
struct LinuxTimespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

// CLOCK_REALTIME now, as a Linux timespec.
LinuxTimespec RealtimeNow();
// Milliseconds from now until `abstime` on CLOCK_REALTIME (or the monotonic
// clock), clamped at 0; for timed waits.
uint32_t MillisUntil(const LinuxTimespec* abstime, bool monotonic);

}  // namespace gesher::bionic
