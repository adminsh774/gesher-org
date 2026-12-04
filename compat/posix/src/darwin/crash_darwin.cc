// gesher-base: report crashes that nothing else handles, on Darwin.
// When a fault's guest disposition is the default, signal_darwin calls
// ReportCrash before terminating: the signal, fault address, and a
// backtrace as <module>+<offset> go to stderr (tools/symbolize.py
// resolves offsets against the linker map). GESHER_TRACE_FAULTS=1 also
// reports faults a guest handler takes.
#include <signal.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

bool TraceFaults() {
  static const bool trace = [] {
    const char* env = getenv("GESHER_TRACE_FAULTS");
    return env != nullptr && env[0] == '1';
  }();
  return trace;
}

void WriteText(const char* text) {
  size_t length = strlen(text);
  while (length > 0) {
    ssize_t n = host::write()(STDERR_FILENO, text, length);
    if (n <= 0) return;
    text += n;
    length -= static_cast<size_t>(n);
  }
}

void PrintAddress(const char* prefix, uintptr_t pc) {
  Dl_info info{};
  char buffer[512];
  if (dladdr(reinterpret_cast<void*>(pc), &info) != 0 && info.dli_fname != nullptr) {
    const char* base = strrchr(info.dli_fname, '/');
    base = base != nullptr ? base + 1 : info.dli_fname;
    uintptr_t offset = pc - reinterpret_cast<uintptr_t>(info.dli_fbase);
    snprintf(buffer, sizeof(buffer), "%s %s+0x%lx", prefix, base,
             static_cast<unsigned long>(offset));
    if (info.dli_sname != nullptr) {
      size_t used = strlen(buffer);
      snprintf(buffer + used, sizeof(buffer) - used, " (%s+0x%lx)", info.dli_sname,
               static_cast<unsigned long>(pc - reinterpret_cast<uintptr_t>(info.dli_saddr)));
    }
  } else {
    snprintf(buffer, sizeof(buffer), "%s 0x%lx", prefix, static_cast<unsigned long>(pc));
  }
  WriteText(buffer);
  WriteText("\n");
}

}  // namespace

void ReportCrash(int sig, const siginfo_t* info, void* context) {
  (void)context;
  char buffer[256];
  const char* name = sig == SIGSEGV    ? "SIGSEGV"
                     : sig == SIGBUS   ? "SIGBUS"
                     : sig == SIGILL   ? "SIGILL"
                     : sig == SIGFPE   ? "SIGFPE"
                     : sig == SIGTRAP  ? "SIGTRAP"
                     : sig == SIGABRT  ? "SIGABRT"
                                       : "signal";
  snprintf(buffer, sizeof(buffer), "gesher: fatal %s (code %d) at %p\n", name,
           info != nullptr ? info->si_code : 0, info != nullptr ? info->si_addr : nullptr);
  WriteText(buffer);
  void* frames[64];
  int count = backtrace(frames, 64);
  for (int i = 0; i < count; ++i) {
    char prefix[16];
    snprintf(prefix, sizeof(prefix), "  #%02d", i);
    PrintAddress(prefix, reinterpret_cast<uintptr_t>(frames[i]));
  }
}

bool CrashTraceEnabled() { return TraceFaults(); }

}  // namespace gesher
