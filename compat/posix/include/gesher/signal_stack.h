// SPDX-License-Identifier: Apache-2.0
// Alternate signal stacks (sigaltstack, SA_ONSTACK), shared by the host POSIX
// and loaded bionic adapters. Each keeps one AltStack per thread and decides
// "on the alternate stack" from a stack pointer, as Linux does
// (kernel/signal.c: on_sig_stack, sas_ss_flags, do_sigaltstack, sigsp,
// __save_altstack, restore_altstack). No delivery state is kept besides the
// stack pointer itself, so a handler that leaves by siglongjmp leaves the
// alternate stack as on Linux, and a signal taken while a handler runs on it
// stays on it.
#pragma once

#include <cstddef>
#include <cstdint>

// Calls fn(arg) on the stack [low, top) (the stack pointer at `top`, aligned
// down to 16 bytes), and returns to the caller's own stack when fn returns.
// fn runs with ordinary unwind information linking back to the caller's frame.
// Meanwhile the thread's TEB stack limits (NT_TIB StackBase/StackLimit) span
// both stacks, as a fiber switch updates them: Windows' frame-based exception
// dispatch (SEH, C++ exceptions, a crash report for a fault inside fn) and
// stack probes accept frames on either. fn may leave by a jump instead of
// returning; gesher_signal_stack_fixup then restores the thread's own limits
// once it runs on its own stack again.
//
// A handler on a small alternate stack has only that room: Win32 calls made
// from it (the console, the loader, a crash report) can need several KiB
// more than the same handler on Linux.
extern "C" void gesher_call_on_stack(void* low, void* top, void (*fn)(void*), void* arg);

// Restores the thread's own TEB stack limits if a function run by
// gesher_call_on_stack left the alternate stack by a jump. Cheap; the signal
// entry points and the fault dispatcher call it first.
extern "C" void gesher_signal_stack_fixup(void);

namespace gesher::signals {

constexpr int kSsOnstack = 1;
constexpr int kSsDisable = 2;
constexpr uint32_t kSsAutodisarm = 1u << 31;

struct AltStack {
  uintptr_t sp = 0;
  size_t size = 0;     // 0: disabled (Linux keeps SS_DISABLE as a zero size)
  uint32_t flags = kSsDisable;  // the ss_flags last set, SS_AUTODISARM included

  // on_sig_stack(): the stack grows down, so its top address is inside.
  // A stack set with SS_AUTODISARM is never reported as in use.
  bool On(uintptr_t at) const {
    if ((flags & kSsAutodisarm) != 0) return false;
    return at > sp && at - sp <= size;
  }

  // sigaltstack's old value, for a thread that is (`on`) or is not on it.
  template <typename Stack>
  void Report(bool on, Stack* out) const {
    out->ss_sp = reinterpret_cast<void*>(sp);
    out->ss_size = size;
    out->ss_flags = static_cast<int>((size == 0 ? kSsDisable : on ? kSsOnstack : 0) |
                                     (flags & kSsAutodisarm));
  }

  // sigaltstack's new value: 0, or the error: EPERM (1), EINVAL (22) or
  // ENOMEM (12), the same numbers in Linux and the Windows CRT. `min` is
  // MINSIGSTKSZ.
  template <typename Stack>
  int Set(bool on, const Stack& in, size_t min) {
    if (on) return 1;  // EPERM
    const uint32_t requested = static_cast<uint32_t>(in.ss_flags);
    const uint32_t mode = requested & ~kSsAutodisarm;
    if (mode != 0 && mode != static_cast<uint32_t>(kSsOnstack) &&
        mode != static_cast<uint32_t>(kSsDisable)) {
      return 22;  // EINVAL
    }
    if (mode == static_cast<uint32_t>(kSsDisable)) {
      sp = 0;
      size = 0;
      flags = requested;
      return 0;
    }
    if (in.ss_size < min) return 12;  // ENOMEM
    sp = reinterpret_cast<uintptr_t>(in.ss_sp);
    size = in.ss_size;
    flags = requested;
    return 0;
  }

  // sigsp(): where a handler with SA_ONSTACK starts, given whether the
  // interrupted code is on this stack: its top, or 0 to stay where it is.
  uintptr_t DeliveryTop(bool sa_onstack, bool on) const {
    if (!sa_onstack || size == 0 || on) return 0;
    return sp + size;
  }
};

// What a delivered frame records (uc_stack) and later restores, as Linux's
// __save_altstack and restore_altstack do: the thread's stack as it was, and
// with SS_AUTODISARM, the stack is disarmed while the handler runs.
struct SavedAltStack {
  AltStack stack;

  template <typename Stack>
  void Save(AltStack* current, Stack* uc_stack) {
    stack = *current;
    if (uc_stack != nullptr) {
      uc_stack->ss_sp = reinterpret_cast<void*>(stack.sp);
      uc_stack->ss_size = stack.size;
      uc_stack->ss_flags = static_cast<int>(stack.flags);
    }
    if ((stack.flags & kSsAutodisarm) != 0) *current = AltStack{};
  }

  // On the handler's return: the frame's uc_stack is applied again (errors
  // other than a bad address are ignored by Linux). `on` is whether the
  // handler's frame is on the stack that is current then.
  template <typename Stack>
  void Restore(AltStack* current, bool on, const Stack* uc_stack, size_t min) {
    if (uc_stack != nullptr) {
      current->Set(on, *uc_stack, min);
      return;
    }
    struct Plain {
      void* ss_sp;
      int ss_flags;
      size_t ss_size;
    } plain{reinterpret_cast<void*>(stack.sp), static_cast<int>(stack.flags), stack.size};
    current->Set(on, plain, min);
  }
};

// gesher-base's (signal.cc): the calling thread's alternate stack, also where
// its fault handlers run an SA_ONSTACK handler (fault_signals.cc). The bionic
// adapter keeps its own per thread.
AltStack& ThreadAltStack();

// gesher-base's (signal.cc): the calling thread's own stack,
// [DeallocationStack, StackBase), also while gesher_call_on_stack has its TEB
// limits spanning an alternate stack, or a handler left that by a jump before
// gesher_signal_stack_fixup ran.
void OwnStackRange(uintptr_t* low, uintptr_t* high);

}  // namespace gesher::signals
