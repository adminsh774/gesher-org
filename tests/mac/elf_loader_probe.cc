// macOS ELF loader probe: loads the synthetic arm64 .so from
// make_probe_so.py through Gesher's loader and executes it — mapping,
// relocations (IRELATIVE, TLSDESC, RELATIVE), the TLS block, and
// TPIDR_EL0 all get exercised on the hosted runner. Prints PASS/FAIL
// lines; exit code 0 only when every check passes.

#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace elf = gesher::elf;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
  std::fflush(stdout);
  if (!ok) ++g_failures;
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
    Check(bump() == 8, "tls_bump() == 8 (TLSDESC + TPIDR_EL0)");
    Check(bump() == 9, "tls_bump() == 9 (counter persists)");
  }

  std::printf("%s\n", g_failures == 0 ? "ELF LOADER PROBE: ALL PASS" : "ELF LOADER PROBE: FAILURES");
  return g_failures == 0 ? 0 : 1;
}
