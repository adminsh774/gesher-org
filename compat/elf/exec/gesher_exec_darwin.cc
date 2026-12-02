// gesher-exec: runs an Android arm64 ELF executable as a macOS process
// (docs/exec.md, docs/decisions/0035-exec-elf-processes.md).
//
//   gesher-exec --elf <program> <argv0> [args...]
//
// --elf loads <program> (a PIE: ET_DYN with PT_INTERP, as the NDK builds
// executables) with Gesher's ELF loader and the bionic shim as the main
// program, the way bionic's linker would: its DT_NEEDED libraries from
// $LD_LIBRARY_PATH (then the program's own directory), init functions
// called with (argc, argv, envp), then its entry point (_start) on a
// stack laid out as Linux's: argc, argv, envp, the auxiliary vector.
// bionic's __libc_init, exit, _exit and getauxval are provided here;
// stdin/stdout/stderr are the inherited descriptors. The exit status is
// the program's (low 8 bits), 128 + signal when it aborts or faults (the
// signal layer terminates it), 1 when it cannot be linked (bionic's
// "CANNOT LINK EXECUTABLE").
//
// The Windows launcher's --sh and --tool modes (gesher_shell.cc,
// gesher_tools.cc) are not ported yet; --spawn is not needed here
// because posix_spawn runs natively (process_bionic_darwin.cc).

#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>
#include "../tls.h"
#include <gesher/storage_policy.h>
#include <gesher/system_properties.h>

#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" char*** _NSGetEnviron(void);
extern "C" void arc4random_buf(void*, size_t);
extern "C" uint64_t gesher_auxv_hwcap(void);
extern "C" uint64_t gesher_auxv_hwcap2(void);

namespace elf = gesher::elf;

// Enters the program: sp = `sp` (argc at [sp]), jump to `entry`.
// AAPCS64: x0 = entry, x1 = sp. Mach-O symbols carry a leading underscore.
extern "C" [[noreturn]] void gesher_exec_enter(void* entry, void* sp);
asm(".text\n"
    ".globl _gesher_exec_enter\n"
    ".p2align 2\n"
    "_gesher_exec_enter:\n"
    "  mov x16, x0\n"
    "  mov sp, x1\n"
    "  mov x29, #0\n"
    "  mov x30, #0\n"
    "  br x16\n");

// Sets the guest thread pointer: guest arm64 code reads TPIDR_EL0 for its
// thread-local accesses, and Darwin leaves that register to user code
// (its own TSD lives in TPIDRRO_EL0).
static void SetGuestThreadPointer(uintptr_t tp) {
  asm volatile("msr tpidr_el0, %0" ::"r"(tp));
}

namespace {

const char* g_name = "gesher-exec";  // for messages: the program's argv[0]

[[noreturn]] void Die(int status, const char* fmt, const char* a = "", const char* b = "") {
  std::fprintf(stderr, fmt, a, b);
  std::fflush(stderr);
  _exit(status);
}

struct ProgramState {
  std::string path;                 // the ELF file
  std::vector<std::string> args;    // argv
  std::vector<std::string> env;     // "NAME=value"
  std::vector<char*> argv, envp;    // NULL-terminated
  std::vector<uint64_t> auxv;       // pairs, AT_NULL-terminated
  alignas(16) uint8_t random[16] = {};
};
ProgramState* g_program = nullptr;

// bionic's data the program may import: __progname.
const char* g_progname = "";

std::atomic<bool> g_exiting{false};

using FinalizeFn = void (*)(void*);
using AtexitFn = int (*)(void (*)(void*), void*, void*);
using GetauxvalFn = uint64_t (*)(uint64_t);
GetauxvalFn g_shim_getauxval = nullptr;

// exit(): __cxa_atexit/atexit handlers (static destructors, the
// executable's .fini_array) in reverse order, stdio flushed, then the
// low 8 bits as the process's exit code, as on Linux.
[[noreturn]] void Exit(int status) {
  if (!g_exiting.exchange(true)) {
    if (auto finalize =
            reinterpret_cast<FinalizeFn>(gesher::bionic::LookupBionicSymbol("__cxa_finalize"))) {
      finalize(nullptr);
    }
  }
  std::fflush(nullptr);
  _exit(status & 0xff);
}

// _exit()/_Exit(): no handlers and no stdio flush, as on Linux.
[[noreturn]] void UnderscoreExit(int status) { _exit(status & 0xff); }

uint64_t Getauxval(uint64_t type) {
  if (g_program != nullptr && type != 0) {
    for (size_t i = 0; i + 1 < g_program->auxv.size(); i += 2) {
      if (g_program->auxv[i] == type) return g_program->auxv[i + 1];
    }
  }
  return g_shim_getauxval != nullptr ? g_shim_getauxval(type) : 0;
}

// bionic's __libc_fini: the executable's .fini_array between crtbegin's
// -1 and crtend's NULL, run in reverse.
void LibcFini(void* array) {
  using Dtor = void (*)();
  auto* fini = static_cast<Dtor*>(array);
  const Dtor minus1 = reinterpret_cast<Dtor>(static_cast<uintptr_t>(-1));
  if (fini == nullptr || fini[0] != minus1) return;
  ++fini;
  size_t count = 0;
  while (fini[count] != nullptr) ++count;
  while (count > 0) {
    Dtor d = fini[--count];
    if (d != minus1) d();
  }
}

// bionic's structors_array_t (libc_init_common.h): the dynamic
// __libc_init uses fini_array only.
struct Structors {
  void* preinit_array;
  void* init_array;
  void* fini_array;
};
using MainFn = int (*)(int, char**, char**);

// __libc_init(raw_args, onexit, main, structors): what the NDK's _start
// calls (crtbegin.c's _start_main). The loader already ran the init
// arrays and set up the thread's TLS block, so this only registers the
// fini array and enters main.
[[noreturn]] void LibcInit(void* raw_args, void (*)(void), MainFn slingshot,
                           const Structors* structors) {
  auto* words = static_cast<uintptr_t*>(raw_args);
  int argc = static_cast<int>(words[0]);
  char** argv = reinterpret_cast<char**>(words + 1);
  char** envp = argv + argc + 1;
  if (structors != nullptr && structors->fini_array != nullptr) {
    if (auto atexit_fn =
            reinterpret_cast<AtexitFn>(gesher::bionic::LookupBionicSymbol("__cxa_atexit"))) {
      atexit_fn(LibcFini, structors->fini_array, nullptr);
    }
  }
  Exit(slingshot(argc, argv, envp));
}

// LD_LIBRARY_PATH's directories (':' separated).
std::vector<std::string> LibraryPath(const std::string& value) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start < value.size()) {
    size_t end = value.find(':', start);
    if (end == std::string::npos) end = value.size();
    if (end > start) out.push_back(value.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

void* ProgramThread(void*) {
  ProgramState& p = *g_program;
  if (!elf::SetupThreadTls()) Die(1, "%s: no TLS block for the program's thread\n", g_name);
  SetGuestThreadPointer(elf::TlsCurrentThreadPointer());

  gesher::bionic::InstallBionicShim();
  // The program is the whole process, so the shim owns every signal: a
  // signal another process sends reaches the program's handlers, and
  // SIG_DFL acts as Linux's default (docs/exec.md).
  gesher::bionic::InstallSignalHook(true);
  g_shim_getauxval =
      reinterpret_cast<GetauxvalFn>(gesher::bionic::LookupBionicSymbol("getauxval"));
  gesher::bionic::AddBionicSymbol("__libc_init", reinterpret_cast<void*>(&LibcInit));
  gesher::bionic::AddBionicSymbol("exit", reinterpret_cast<void*>(&Exit));
  gesher::bionic::AddBionicSymbol("_exit", reinterpret_cast<void*>(&UnderscoreExit));
  gesher::bionic::AddBionicSymbol("_Exit", reinterpret_cast<void*>(&UnderscoreExit));
  gesher::bionic::AddBionicSymbol("getauxval", reinterpret_cast<void*>(&Getauxval));
  gesher::bionic::AddBionicSymbol("__progname", &g_progname);

  int argc = static_cast<int>(p.args.size());
  elf::SetInitArguments(argc, p.argv.data(), p.envp.data());

  elf::LoadOptions options;
  options.main_executable = true;
  for (const std::string& e : p.env) {
    if (e.rfind("LD_LIBRARY_PATH=", 0) == 0) {
      options.environment_search_paths = LibraryPath(e.substr(16));
    }
  }
  size_t slash = p.path.find_last_of('/');
  if (slash != std::string::npos) options.search_paths.push_back(p.path.substr(0, slash));

  std::string error;
  elf::Library* lib = elf::Load(p.path.c_str(), &error, options);
  if (lib == nullptr) Die(1, "CANNOT LINK EXECUTABLE \"%s\": %s\n", g_name, error.c_str());
  elf::ExecutableInfo info;
  if (!elf::GetExecutableInfo(lib, &info) || info.entry == nullptr) {
    Die(1, "CANNOT LINK EXECUTABLE \"%s\": %s has no entry point\n", g_name, p.path.c_str());
  }
  if (!info.has_interp) {
    std::fprintf(stderr, "%s: warning: %s has no PT_INTERP (a shared library?); entering it anyway\n",
                 g_name, p.path.c_str());
  }

  // The auxiliary vector (getauxval answers from it too). AT_PAGESZ is
  // the host page size: the guest page size story is the host's (16 KiB
  // on Apple Silicon), matching sysconf and /proc/self/auxv.
  arc4random_buf(p.random, sizeof(p.random));
  const uint64_t auxv[] = {
      3, reinterpret_cast<uint64_t>(info.phdr),   // AT_PHDR
      4, 56,                                      // AT_PHENT: sizeof(Elf64_Phdr)
      5, info.phnum,                              // AT_PHNUM
      6, static_cast<uint64_t>(sysconf(_SC_PAGESIZE)),  // AT_PAGESZ
      7, 0,                                       // AT_BASE: no interpreter mapped
      8, 0,                                       // AT_FLAGS
      9, reinterpret_cast<uint64_t>(info.entry),  // AT_ENTRY
      11, 10000, 12, 10000, 13, 10000, 14, 10000,  // AT_UID, AT_EUID, AT_GID, AT_EGID
      15, reinterpret_cast<uint64_t>("aarch64"),   // AT_PLATFORM
      16, gesher_auxv_hwcap(),                    // AT_HWCAP
      17, 100,                                    // AT_CLKTCK
      23, 0,                                      // AT_SECURE
      25, reinterpret_cast<uint64_t>(p.random),   // AT_RANDOM
      26, gesher_auxv_hwcap2(),                   // AT_HWCAP2
      31, reinterpret_cast<uint64_t>(p.argv[0]),  // AT_EXECFN
      0, 0};                                      // AT_NULL
  p.auxv.assign(std::begin(auxv), std::end(auxv));
  // getuid() and the like answer for the shim; ask it for consistency.
  if (g_shim_getauxval != nullptr) {
    for (size_t i = 0; i + 1 < p.auxv.size(); i += 2) {
      if (p.auxv[i] >= 11 && p.auxv[i] <= 14) p.auxv[i + 1] = g_shim_getauxval(p.auxv[i]);
    }
  }

  // The initial stack: argc, argv[], NULL, envp[], NULL, auxv pairs.
  size_t words = 1 + p.argv.size() + p.envp.size() + p.auxv.size();
  auto* raw = static_cast<uint8_t*>(__builtin_alloca(words * 8 + 32));
  auto* block = reinterpret_cast<uint64_t*>((reinterpret_cast<uintptr_t>(raw) + 15) & ~uintptr_t{15});
  size_t w = 0;
  block[w++] = static_cast<uint64_t>(argc);
  for (char* a : p.argv) block[w++] = reinterpret_cast<uint64_t>(a);
  for (char* e : p.envp) block[w++] = reinterpret_cast<uint64_t>(e);
  for (uint64_t a : p.auxv) block[w++] = a;
  std::fflush(nullptr);
  gesher_exec_enter(info.entry, block);
  return nullptr;  // unreachable: _start never returns
}

int RunElf(const std::string& path, const std::vector<std::string>& args) {
  static ProgramState state;
  g_program = &state;
  state.path = path;
  state.args = args;
  for (char** e = *_NSGetEnviron(); *e != nullptr; ++e) state.env.emplace_back(*e);
  for (std::string& a : state.args) state.argv.push_back(a.data());
  state.argv.push_back(nullptr);
  for (std::string& e : state.env) state.envp.push_back(e.data());
  state.envp.push_back(nullptr);
  g_name = state.args.empty() ? "gesher-exec" : state.args[0].c_str();
  const char* base = std::strrchr(g_name, '/');
  g_progname = base != nullptr ? base + 1 : g_name;

  // Linux's default 8 MiB stack. NDK code does not probe the stack the
  // way host code does, so give the program thread the full stack.
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 8u << 20);
  pthread_t thread;
  if (pthread_create(&thread, &attr, ProgramThread, nullptr) != 0) {
    Die(1, "%s: cannot create the program's thread\n", g_name);
  }
  pthread_attr_destroy(&attr);
  pthread_join(thread, nullptr);
  // _start never returns; the program ends with exit().
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  gesher::InitializeExternalStoragePolicy();
  // Publish the inherited property session before anything copies the env.
  gesher::properties::Initialize();

  std::vector<std::string> args(argv + 1, argv + argc);
  if (args.size() >= 3 && args[0] == "--elf") {
    return RunElf(args[1], std::vector<std::string>(args.begin() + 2, args.end()));
  }
  std::fprintf(stderr, "usage: gesher-exec --elf <program> <argv0> [args...]\n");
  return 2;
}
