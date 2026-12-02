// gesher: the native-arm64 implementation of the arm64 runtime front end
// (gesher/arm64_runtime.h). On Windows that header fronts the translator
// DLL (compat/arm64/arm64_runtime.cc, ADR 0047); on Apple silicon the guest
// is the host, so binding is the identity, calls are direct, and guest TLS
// is the ELF loader's own TLS (compat/elf/tls.cc) reached through a small
// adapter keyed by thread-pointer offset.
//
// Built only on Apple (compat/elf/elf.cmake). The ELF loader's native path
// (GESHER_ELF_NATIVE_ARM64) loads with its internal shims; this file
// provides the public API for the JNI bridge and any other caller.

#include <gesher/arm64_runtime.h>

#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "tls.h"

// The TLSDESC static resolver, defined by the ELF loader's native path
// (compat/elf/elf_loader.cc): returns descriptor[1], the TP offset.
extern "C" uint64_t gesher_tlsdesc_static(const uint64_t* descriptor);

namespace gesher::arm64 {

bool EnsureLoaded() { return true; }

bool Available() { return true; }

void AddCode(const void*, size_t, const char*) {}

void RemoveCode(const void*, size_t) {}

void* BindHostFunction(void* host_fn) { return host_fn; }

void UnbindHostFunction(void*) {}

void* HostEntry(const void* fn) { return const_cast<void*>(fn); }

uint64_t Call(const void* fn, const uint64_t* args, size_t nargs) {
  if (fn == nullptr) return 0;
  using Fn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                          uint64_t);
  uint64_t a[8] = {};
  for (size_t i = 0; i < nargs && i < 8; ++i) a[i] = args[i];
  // AAPCS64 callees ignore argument registers they do not take.
  return reinterpret_cast<Fn>(const_cast<void*>(fn))(a[0], a[1], a[2], a[3], a[4], a[5], a[6],
                                                     a[7]);
}

namespace {

// The public TLS API is keyed by TP offset; tls.cc is keyed by TlsModule*.
// The adapter owns one TlsModule per live registration.
std::mutex g_tls_mutex;
std::unordered_map<int64_t, elf::TlsModule*> g_tls_modules;

elf::TlsModule* FindModule(int64_t offset) {
  auto it = g_tls_modules.find(offset);
  return it == g_tls_modules.end() ? nullptr : it->second;
}

}  // namespace

int64_t TlsRegister(size_t total_size, size_t align) {
  auto* module = new elf::TlsModule();
  module->present = true;
  module->total_size = total_size;
  module->align = align;
  // Hold the adapter lock across assignment and insertion (adapter lock
  // outer, tls.cc's lock inner, as in TlsPrepare) so a concurrent
  // Prepare/Publish/Rollback cannot miss the module in between.
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  if (!elf::TlsAssignModule(module, false) || !module->is_static) {
    // The public contract has no dynamic-only outcome: a module that does
    // not fit the static area is refused, as on the translator path.
    elf::TlsRollbackModule(module);
    delete module;
    return kTlsRegisterFailed;
  }
  g_tls_modules[module->tp_offset] = module;
  return module->tp_offset;
}

bool TlsPrepare(int64_t offset, const void* image, size_t image_size, size_t total_size) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  elf::TlsModule* module = FindModule(offset);
  if (module == nullptr) return false;
  // The static reservation was sized at registration; a different extent
  // here would copy past it into the adjacent module.
  if (total_size != module->total_size || image_size > module->total_size) {
    std::fprintf(stderr,
                 "gesher: TLS prepare extent mismatch (registered %zu, got total %zu image %zu)\n",
                 module->total_size, total_size, image_size);
    return false;
  }
  const void* old_image = module->init_image;
  const size_t old_size = module->init_size;
  module->init_image = image;
  module->init_size = image_size;
  if (!elf::TlsPrepareModule(module)) {
    // A failed prepare must not leave the module half-mutated.
    module->init_image = old_image;
    module->init_size = old_size;
    return false;
  }
  return true;
}

void TlsPublish(int64_t offset, const void* image, size_t image_size, size_t total_size) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  elf::TlsModule* module = FindModule(offset);
  if (module == nullptr) return;
  if (total_size != module->total_size || image_size > module->total_size) {
    // Publish cannot report failure; say so loudly instead of leaving
    // other threads with an unpublished TLS image and no diagnostic.
    std::fprintf(stderr,
                 "gesher: TLS publish extent mismatch (registered %zu, got total %zu image %zu)\n",
                 module->total_size, total_size, image_size);
    return;
  }
  module->init_image = image;
  module->init_size = image_size;
  elf::TlsPublishModule(module);
}

bool TlsRollback(int64_t offset, size_t /*total_size*/) {
  std::lock_guard<std::mutex> lock(g_tls_mutex);
  elf::TlsModule* module = FindModule(offset);
  if (module == nullptr) return false;
  if (!elf::TlsRollbackModule(module)) return false;
  g_tls_modules.erase(offset);
  delete module;
  return true;
}

void AddVaListFunction(const void*, int) {}

// Loaded code is host code: there is no translated guest region, so the JNI
// bridge takes its host path for every native (the only path on Darwin,
// where the proxy table's va_list forms take the native va_list).
bool IsGuestCode(const void*) { return false; }

// The Darwin-built shim is the arm64 definition of every libc symbol, so
// there is no translator guest definition to substitute.
void* GuestSymbol(const char*) { return nullptr; }

void* TlsDescStatic() { return reinterpret_cast<void*>(&gesher_tlsdesc_static); }

#if defined(__aarch64__)
// Runs `entry` with SP = `block` (the Linux initial stack, 16-byte aligned
// by the caller), preserving the host's callee-saved registers (x19-x30,
// q8-q15, and x18, which shadow-call-stack guest code claims) and SP, so a
// guest entry that returns without restoring them cannot corrupt the
// host, under AAPCS64 callee-saved preservation: x19 holds the host SP
// across the call, so the restore itself relies on the guest honouring
// the callee-saved contract for x19 (as any AAPCS64 callee must).
// Returns X0 if the entry returns. Mach-O prefixes the C symbol with an
// underscore.
extern "C" uint64_t gesher_arm64_run_program(const void* entry, const uint64_t* block);
asm(
    ".text\n"
    ".p2align 4\n"
    ".globl _gesher_arm64_run_program\n"
    "_gesher_arm64_run_program:\n"
    "  stp x19, x20, [sp, #-240]!\n"
    "  stp x21, x22, [sp, #16]\n"
    "  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n"
    "  stp x27, x28, [sp, #64]\n"
    "  stp x29, x30, [sp, #80]\n"
    "  stp q8, q9, [sp, #96]\n"
    "  stp q10, q11, [sp, #128]\n"
    "  stp q12, q13, [sp, #160]\n"
    "  stp q14, q15, [sp, #192]\n"
    "  str x18, [sp, #224]\n"
    "  mov x19, sp\n"
    "  mov sp, x1\n"
    "  blr x0\n"
    "  mov sp, x19\n"
    "  ldr x18, [sp, #224]\n"
    "  ldp q14, q15, [sp, #192]\n"
    "  ldp q12, q13, [sp, #160]\n"
    "  ldp q10, q11, [sp, #128]\n"
    "  ldp q8, q9, [sp, #96]\n"
    "  ldp x21, x22, [sp, #16]\n"
    "  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n"
    "  ldp x27, x28, [sp, #64]\n"
    "  ldp x29, x30, [sp, #80]\n"
    "  ldp x19, x20, [sp], #240\n"
    "  ret\n");
#endif

uint64_t RunProgram(const void* entry, const uint64_t* block, size_t /*words*/) {
#if defined(__aarch64__)
  if (entry == nullptr || block == nullptr) return 0;
  if ((reinterpret_cast<uintptr_t>(block) & 15) != 0) return 0;  // guest SP stays 16-aligned
  return gesher_arm64_run_program(entry, block);
#else
  (void)entry;
  (void)block;
  return 0;  // No arm64 guest can run off arm64; gesher-exec launches itself.
#endif
}

uint64_t CallIfuncResolver(const void* resolver) {
  // bionic's arm64 IFUNC resolvers take (hwcap | _IFUNC_ARG_HWCAP, &arg),
  // with the capabilities getauxval reports (kGuestHwcap).
  struct IfuncArg {
    uint64_t size;
    uint64_t hwcap;
    uint64_t hwcap2;
  };
  IfuncArg arg = {sizeof(IfuncArg), kGuestHwcap, 0};
  uint64_t args[2] = {kGuestHwcap | (1ull << 62), reinterpret_cast<uint64_t>(&arg)};
  return Call(resolver, args, 2);
}

}  // namespace gesher::arm64
