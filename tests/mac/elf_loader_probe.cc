// macOS ELF loader probe: loads the synthetic arm64 .so from
// make_probe_so.py through Gesher's loader and executes it — mapping,
// relocations (IRELATIVE, TLSDESC, RELATIVE), the TLS block, and
// the TPIDR_EL0 rewrite (XNU owns that register; guest mrs/msr sites
// branch to stubs reading the TSD thread block) all get exercised on
// the hosted runner. Prints PASS/FAIL lines; exit code 0 only when
// every check passes. INFO lines report platform facts (anonymous RX
// execution, MAP_JIT, TSD layout, raw TPIDR_EL0) without gating.

#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>

#include <cstdio>
#include <cstring>
#include <string>

#include <pthread.h>
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>

// Diagnostic: name the static-init cycle behind the pre-banner
// __cxa_guard recursive-initialisation abort (probe 138: no banner,
// one libc++abi line, exit 134). Armed at constructor priority 101 so
// it is live before other initialisers run; writes a backtrace to fd 2
// and exits 134, preserving the abort's exit code. The handler resets
// SIGABRT to its default first so a fault inside backtrace terminates
// instead of re-entering, and arming warms up backtrace() once so its
// lazy unwind setup happens outside the handler.
#include <execinfo.h>
namespace {
void AbortBacktrace(int) {
  signal(SIGABRT, SIG_DFL);
  void* frames[64];
  int n = backtrace(frames, 64);
  backtrace_symbols_fd(frames, n, 2);
  _exit(134);
}
__attribute__((constructor(101))) void ArmAbortBacktrace() {
  void* warm[8];
  (void)backtrace(warm, 8);
  struct sigaction sa {};
  sa.sa_handler = &AbortBacktrace;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGABRT, &sa, nullptr);
}
}  // namespace

#include <cerrno>
#include <cstdint>

#ifdef __APPLE__
#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif
extern "C" void pthread_jit_write_protect_np(int);
#endif

namespace elf = gesher::elf;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
  std::fflush(stdout);
  if (!ok) ++g_failures;
}

// Platform facts the loader design depends on, reported not gated:
// can anonymous memory become executable (the entitlement question),
// does MAP_JIT work, what does XNU put in TPIDR_EL0, and where do
// pthread TSD slots sit relative to TPIDRRO_EL0?
void ReportPlatformFacts() {
  // mov w0, #7; ret
  static const uint32_t kCode[2] = {0x528000E0u, 0xD65F03C0u};
  using Fn = int (*)();
  void* page = mmap(nullptr, 16384, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (page == MAP_FAILED) {
    std::printf("INFO: anonymous mmap failed errno=%d\n", errno);
  } else {
    std::memcpy(page, kCode, sizeof(kCode));
    if (mprotect(page, 16384, PROT_READ | PROT_EXEC) == 0) {
      __builtin___clear_cache(static_cast<char*>(page), static_cast<char*>(page) + 8);
      int v = reinterpret_cast<Fn>(page)();
      std::printf("INFO: anonymous RW->RX execution: %s (returned %d)\n",
                  v == 7 ? "OK" : "WRONG VALUE", v);
    } else {
      std::printf("INFO: anonymous RW->RX mprotect failed errno=%d\n", errno);
    }
    munmap(page, 16384);
  }
#ifdef __APPLE__
  void* jit = mmap(nullptr, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
  if (jit == MAP_FAILED) {
    std::printf("INFO: MAP_JIT mmap failed errno=%d\n", errno);
  } else {
    pthread_jit_write_protect_np(0);
    std::memcpy(jit, kCode, sizeof(kCode));
    pthread_jit_write_protect_np(1);
    __builtin___clear_cache(static_cast<char*>(jit), static_cast<char*>(jit) + 8);
    int v = reinterpret_cast<Fn>(jit)();
    std::printf("INFO: MAP_JIT execution: %s (returned %d)\n", v == 7 ? "OK" : "WRONG VALUE", v);
    munmap(jit, 16384);
  }
  uintptr_t tpidr = 0, tpidrro = 0;
  asm volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
  asm volatile("mrs %0, tpidrro_el0" : "=r"(tpidrro));
  std::printf("INFO: TPIDR_EL0=0x%lx TPIDRRO_EL0=0x%lx\n",
              static_cast<unsigned long>(tpidr), static_cast<unsigned long>(tpidrro));
  pthread_key_t key = 0;
  if (pthread_key_create(&key, nullptr) == 0) {
    static int marker = 0;
    pthread_setspecific(key, &marker);
    const uintptr_t* slots = reinterpret_cast<const uintptr_t*>(tpidrro);
    int found = -1;
    for (int i = 0; i < 64; ++i) {
      if (slots[i] == reinterpret_cast<uintptr_t>(&marker)) { found = i; break; }
    }
    std::printf("INFO: pthread key %u TSD slot index from TPIDRRO_EL0: %d\n",
                static_cast<unsigned>(key), found);
    pthread_key_delete(key);
  }
#endif
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: elf_loader_probe <libprobe.so>\n");
    return 2;
  }
  if (!elf::SetupThreadTls()) {
    Check(false, "SetupThreadTls");
    return 1;
  }
  gesher::bionic::InstallBionicShim();

  std::string error;
  elf::Library* lib = elf::Load(argv[1], &error);
  if (lib == nullptr) {
    std::printf("FAIL: Load: %s\n", error.c_str());
    return 1;
  }
  Check(true, "Load libprobe.so");

  using AddFn = int (*)(int, int);
  auto add = reinterpret_cast<AddFn>(elf::Lookup(lib, "gesher_probe_add"));
  Check(add != nullptr, "Lookup gesher_probe_add");
  if (add != nullptr) Check(add(2, 3) == 5, "gesher_probe_add(2, 3) == 5");

  auto* flag = static_cast<int*>(elf::Lookup(lib, "gesher_probe_init_flag"));
  Check(flag != nullptr, "Lookup gesher_probe_init_flag");
  if (flag != nullptr) Check(*flag == 99, "init array ran (flag == 99)");

  using IntFn = int (*)();
  auto ifunc = reinterpret_cast<IntFn>(elf::Lookup(lib, "gesher_probe_ifunc"));
  Check(ifunc != nullptr, "Lookup gesher_probe_ifunc");
  if (ifunc != nullptr) Check(ifunc() == 42, "gesher_probe_ifunc() == 42 (IRELATIVE)");

  auto bump = reinterpret_cast<IntFn>(elf::Lookup(lib, "gesher_probe_tls_bump"));
  Check(bump != nullptr, "Lookup gesher_probe_tls_bump");
  if (bump != nullptr) {
    Check(bump() == 8, "tls_bump() == 8 (TLSDESC + rewritten mrs tpidr_el0)");
    Check(bump() == 9, "tls_bump() == 9 (counter persists)");
  }

  // The resolver read the TLS counter through tpidr_el0 while Link was
  // running; 7 proves the TP rewrite happened before IFUNC resolution.
  auto ifunc_tls = reinterpret_cast<IntFn>(elf::Lookup(lib, "gesher_probe_ifunc_tls"));
  Check(ifunc_tls != nullptr, "Lookup gesher_probe_ifunc_tls");
  if (ifunc_tls != nullptr)
    Check(ifunc_tls() == 7, "ifunc resolver read TLS counter 7 at resolve time");

  // The literal-pool word matches the mrs encoding; $d mapping symbols
  // mark it as data, so the TP scan must leave it byte-identical.
  auto data_word = reinterpret_cast<IntFn>(elf::Lookup(lib, "gesher_probe_data_word"));
  Check(data_word != nullptr, "Lookup gesher_probe_data_word");
  if (data_word != nullptr)
    Check(static_cast<uint32_t>(data_word()) == 0xD53BD041u,
          "data word 0xD53BD041 survived the TP scan ($d range)");

  auto roundtrip = reinterpret_cast<IntFn>(elf::Lookup(lib, "gesher_probe_msr_roundtrip"));
  Check(roundtrip != nullptr, "Lookup gesher_probe_msr_roundtrip");
  if (roundtrip != nullptr)
    Check(roundtrip() == 1, "msr/mrs tpidr_el0 roundtrip sees one thread block");

  ReportPlatformFacts();

  std::printf("%s\n", g_failures == 0 ? "ELF LOADER PROBE: ALL PASS" : "ELF LOADER PROBE: FAILURES");
  return g_failures == 0 ? 0 : 1;
}
