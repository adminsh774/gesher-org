// The ELF loader's raw system calls and its rewrite of code made at run time
// (compat/elf/fs_rewrite.h, ADR 0084), on hand-assembled code in fake objects
// registered with the real rewriter: no NDK library needed.
//
//  1. A `syscall` in an object's code becomes ud2 at load and is emulated
//     through the handler SetRawSyscallHandler installs (number and the six
//     argument registers in, the result in %rax).
//  2. Code written into an object after its load and made executable with
//     ProtectLoadedMemory stays non-executable until it runs; then its raw
//     system call and its %fs:0x28 read are rewritten and it runs.
//  3. A self-unpacking object (its .eh_frame_hdr outside its file bytes): the
//     load rewrites none of its bytes (they are "compressed"); its initializer
//     runs once DeferUnpackedCode has made its pages wait, maps fresh pages
//     over its image with MapLoadedMemory (MAP_FIXED, as UPX does), writes
//     code there and makes it executable; that code is rewritten as it runs,
//     including a system call stub written at run time and entered by `ret`.
//  4. An object whose code is encrypted in place (its FDE-covered bytes look
//     random, issue #510): nothing is rewritten at load; its unpacker makes
//     the ciphertext and its own page read-write-execute, and the ciphertext
//     in that page stays unchanged until it is decrypted and made
//     read-execute; then the decrypted code is rewritten as it runs.
//
// Prints "elf_deferred_code_test all passed" and exits 0 on success.

#include <elf.h>
#include <sys/mman.h>
#include <unistd.h>
#include <windows.h>

#include <gesher/elf_loader.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "fs_rewrite.h"

namespace elf = gesher::elf;

#define SYSV __attribute__((sysv_abi))

namespace {

int failures = 0;
void Check(const char* what, bool ok) {
  std::printf("%-72s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++failures;
}

constexpr size_t kPage = 4096;

// The handler: number * 1000 + first argument; the six arguments recorded.
int64_t g_args[6];
int64_t RawHandler(int64_t nr, const int64_t args[6]) {
  std::memcpy(g_args, args, sizeof(g_args));
  return nr * 1000 + args[0];
}

// A minimal ELF image: one executable PT_LOAD of `file_pages` pages that
// spans `pages`, and optionally a PT_GNU_EH_FRAME at `eh_vaddr`.
struct FakeFile {
  alignas(Elf64_Ehdr) std::array<uint8_t, sizeof(Elf64_Ehdr) + 2 * sizeof(Elf64_Phdr)> bytes{};
  FakeFile(size_t file_pages, size_t pages, uint64_t eh_vaddr) {
    auto* header = reinterpret_cast<Elf64_Ehdr*>(bytes.data());
    header->e_phoff = sizeof(Elf64_Ehdr);
    header->e_phnum = eh_vaddr != 0 ? 2 : 1;
    auto* segment = reinterpret_cast<Elf64_Phdr*>(bytes.data() + header->e_phoff);
    segment[0].p_type = PT_LOAD;
    segment[0].p_flags = PF_R | PF_X;
    segment[0].p_filesz = file_pages * kPage;
    segment[0].p_memsz = pages * kPage;
    if (eh_vaddr != 0) {
      segment[1].p_type = PT_GNU_EH_FRAME;
      segment[1].p_flags = PF_R;
      segment[1].p_vaddr = eh_vaddr;
      segment[1].p_memsz = segment[1].p_filesz = 16;
    }
  }
};

// The fake object's image: gesher-base memory, so that MAP_FIXED can replace it.
uint8_t* MapImage(size_t pages) {
  void* p = mmap(nullptr, pages * kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
}

DWORD Protection(const void* p) {
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(p, &info, sizeof(info)) == 0) return 0;
  return info.Protect;
}
bool Executable(const void* p) {
  return (Protection(p) & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY)) != 0;
}

using Fn = int64_t (SYSV*)(int64_t);

// mov $nr,%eax; syscall; ret
std::vector<uint8_t> SyscallCode(uint8_t nr) { return {0xB8, nr, 0, 0, 0, 0x0F, 0x05, 0xC3}; }
// mov %fs:0x28,%rax; ret
const std::vector<uint8_t> kGuardCode = {0x64, 0x48, 0x8B, 0x04, 0x25, 0x28, 0, 0, 0, 0xC3};

int64_t TebSelf() { return reinterpret_cast<int64_t>(NtCurrentTeb()); }

void TestLoadTimeSyscall() {
  uint8_t* image = MapImage(1);
  if (image == nullptr) return Check("load time: image mapped", false);
  std::vector<uint8_t> code = SyscallCode(39);
  std::memcpy(image, code.data(), code.size());
  FakeFile file(1, 1, 0);
  elf::FsRewriteStats stats;
  std::string error;
  bool ok = elf::RewriteFsAccesses("deferred-test-static", file.bytes.data(), file.bytes.size(),
                                   image, image, kPage, &stats, &error);
  Check("load time: rewrite succeeds", ok);
  Check("load time: one raw syscall found", stats.syscalls == 1 && !stats.self_unpacking);
  Check("load time: syscall became ud2 (0F 0B)", image[5] == 0x0F && image[6] == 0x0B);
  if (!ok || mprotect(image, kPage, PROT_READ | PROT_EXEC) != 0) return;
  int64_t r = reinterpret_cast<Fn>(image)(5);
  Check("load time: emulated getpid(39) gets %rdi and returns %rax", r == 39005 && g_args[0] == 5);
  // The rewritten code copied elsewhere and run there (UPX's stub copies
  // itself into an anonymous mapping): the copy's ud2 is the same call.
  void* copy = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
  if (copy != nullptr) std::memcpy(copy, image, 64);
  Check("copied code: the copy of a rewritten syscall is emulated too",
        copy != nullptr && reinterpret_cast<Fn>(copy)(8) == 39008);
}

void TestRunTimeCode() {
  uint8_t* image = MapImage(3);
  if (image == nullptr) return Check("run time: image mapped", false);
  std::memset(image, 0xC3, 3 * kPage);
  FakeFile file(1, 3, 0);
  elf::FsRewriteStats stats;
  std::string error;
  bool ok = elf::RewriteFsAccesses("deferred-test-runtime", file.bytes.data(), file.bytes.size(),
                                   image, image, 3 * kPage, &stats, &error);
  Check("run time: object registered", ok);
  if (!ok) return;
  // Pages 1 and 2: written now, then made executable.
  std::vector<uint8_t> code = SyscallCode(7);
  std::memcpy(image + kPage, code.data(), code.size());
  std::memcpy(image + 2 * kPage, kGuardCode.data(), kGuardCode.size());
  Check("run time: ProtectLoadedMemory(PROT_READ|PROT_EXEC)",
        elf::ProtectLoadedMemory(image + kPage, 2 * kPage, PROT_READ | PROT_EXEC) == 0);
  Check("run time: pages wait non-executable", !Executable(image + kPage) &&
                                                   !Executable(image + 2 * kPage));
  int64_t r = reinterpret_cast<Fn>(image + kPage)(11);
  Check("run time: raw syscall in code written at run time emulated", r == 7011);
  Check("run time: its page rewritten and executable now",
        Executable(image + kPage) && image[kPage + 6] == 0x0B);
  Check("run time: the other page still waits", !Executable(image + 2 * kPage));
  int64_t guard = reinterpret_cast<Fn>(image + 2 * kPage)(0);
  Check("run time: %fs:0x28 in code written at run time reads the TEB", guard == TebSelf());
  Check("run time: %fs prefix rewritten to %gs", image[2 * kPage] == 0x65);
  // Patched again and made executable again: rewritten again.
  Check("run time: made writable", elf::ProtectLoadedMemory(image + kPage, kPage,
                                                            PROT_READ | PROT_WRITE) == 0);
  code = SyscallCode(9);
  std::memcpy(image + kPage, code.data(), code.size());
  elf::ProtectLoadedMemory(image + kPage, kPage, PROT_READ | PROT_EXEC);
  r = reinterpret_cast<Fn>(image + kPage)(1);
  Check("run time: code patched again is rewritten again", r == 9001);
  // Outside any object, PROT_EXEC is as asked.
  uint8_t* other = MapImage(1);
  Check("run time: memory of no object is executable at once",
        other != nullptr && elf::ProtectLoadedMemory(other, kPage, PROT_READ | PROT_EXEC) == 0 &&
            Executable(other));
  // ...unless a raw system call asks (UPX 5 maps its decompressor from a
  // memfd): that code waits for its first execution and is rewritten then.
  void* raw = elf::MapLoadedMemory(nullptr, kPage, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, true);
  Check("raw mmap: read-write memory is mapped as asked", raw != MAP_FAILED);
  if (raw == MAP_FAILED) return;
  code = SyscallCode(39);
  std::memcpy(raw, code.data(), code.size());
  Check("raw mprotect: executable memory outside every object waits",
        elf::ProtectLoadedMemory(raw, kPage, PROT_READ | PROT_EXEC, true) == 0 && !Executable(raw));
  Check("raw mprotect: its raw syscall is emulated when it runs",
        reinterpret_cast<Fn>(raw)(4) == 39004 && Executable(raw));
  Check("raw mmap: unmapped", elf::UnmapLoadedMemory(raw, kPage) == 0);
  void* raw_exec = elf::MapLoadedMemory(nullptr, kPage, PROT_READ | PROT_WRITE | PROT_EXEC,
                                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, true);
  Check("raw mmap: read-write-execute memory waits", raw_exec != MAP_FAILED && !Executable(raw_exec));
  if (raw_exec != MAP_FAILED) {
    std::memcpy(raw_exec, code.data(), code.size());
    Check("raw mmap: its raw syscall is emulated when it runs",
          reinterpret_cast<Fn>(raw_exec)(6) == 39006);
    elf::UnmapLoadedMemory(raw_exec, kPage);
  }
}

void TestSelfUnpacking() {
  // Page 0: the "unpacker" (file bytes); pages 1-3: its image, not in the
  // file (p_filesz is one page), where .eh_frame_hdr points as well.
  uint8_t* image = MapImage(4);
  if (image == nullptr) return Check("unpacking: image mapped", false);
  std::memset(image, 0xCC, 4 * kPage);
  // The initializer at 0 makes a raw syscall and returns. The "compressed"
  // bytes after it look like a syscall and an %fs access: the load must leave
  // them alone.
  std::vector<uint8_t> init = SyscallCode(39);
  std::memcpy(image, init.data(), init.size());
  const uint8_t compressed[] = {0x0F, 0x05, 0x64, 0x48, 0x8B, 0x04, 0x25, 0x28, 0, 0, 0};
  std::memcpy(image + 0x100, compressed, sizeof(compressed));
  FakeFile file(1, 4, kPage + 0x40);
  elf::FsRewriteStats stats;
  std::string error;
  bool ok = elf::RewriteFsAccesses("deferred-test-unpacking", file.bytes.data(), file.bytes.size(),
                                   image, image, 4 * kPage, &stats, &error);
  Check("unpacking: detected (.eh_frame_hdr outside the file bytes)", ok && stats.self_unpacking);
  Check("unpacking: no byte rewritten at load",
        image[6] == 0x05 && std::memcmp(image + 0x100, compressed, sizeof(compressed)) == 0);
  if (!ok || mprotect(image, kPage, PROT_READ | PROT_EXEC) != 0) return;
  Check("unpacking: DeferUnpackedCode",
        elf::DeferUnpackedCode("deferred-test-unpacking", file.bytes.data(), image, &error));
  Check("unpacking: its code waits non-executable", !Executable(image));
  int64_t r = reinterpret_cast<Fn>(image)(2);
  Check("unpacking: its initializer runs, its raw syscall emulated", r == 39002);
  Check("unpacking: only what ran was rewritten",
        image[6] == 0x0B && std::memcmp(image + 0x100, compressed, sizeof(compressed)) == 0);

  // Unpacked: fresh pages over the image (MAP_FIXED), code written, made
  // executable: a stack-guard function (page 1), and a system call stub
  // (page 3) entered only by `ret` from page 2, as UPX's munmap stub is.
  void* fixed = elf::MapLoadedMemory(image + kPage, 3 * kPage, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  Check("unpacking: MapLoadedMemory(MAP_FIXED) over the image", fixed == image + kPage);
  if (fixed != image + kPage) return;
  std::memcpy(image + kPage, kGuardCode.data(), kGuardCode.size());
  const uint8_t via_ret[] = {0x48, 0x8D, 0x05, 0xF9, 0x0F, 0, 0,  // lea 0xff9(%rip),%rax: page 3
                             0x50,                                // push %rax
                             0xB8, 0x0B, 0, 0, 0,                 // mov $11,%eax
                             0xC3};                               // ret -> page 3
  std::memcpy(image + 2 * kPage, via_ret, sizeof(via_ret));
  const uint8_t stub[] = {0x0F, 0x05, 0xC3};  // syscall; ret
  std::memcpy(image + 3 * kPage, stub, sizeof(stub));
  Check("unpacking: unpacked pages made executable",
        elf::ProtectLoadedMemory(image + kPage, 3 * kPage, PROT_READ | PROT_EXEC) == 0 &&
            !Executable(image + kPage));
  Check("unpacking: stack guard in unpacked code reads the TEB",
        reinterpret_cast<Fn>(image + kPage)(0) == TebSelf());
  Check("unpacking: a syscall stub reached only by `ret` is emulated",
        reinterpret_cast<Fn>(image + 2 * kPage)(3) == 11003);
  Check("unpacking: UnmapLoadedMemory", elf::UnmapLoadedMemory(image + kPage, 3 * kPage) == 0);
}

// UPX 5: a memfd ftruncated to a size that ends in a partial page, mapped
// MAP_SHARED|MAP_FIXED over a library's image, written, msynced and unmapped;
// the memfd then holds what was written (it is mapped again to be run).
void TestSharedCopy() {
  uint8_t* image = MapImage(3);
  if (image == nullptr) return Check("shared copy: image mapped", false);
  FakeFile file(1, 3, 0);
  elf::FsRewriteStats stats;
  std::string error;
  if (!elf::RewriteFsAccesses("deferred-test-shared", file.bytes.data(), file.bytes.size(), image,
                              image, 3 * kPage, &stats, &error)) {
    return Check("shared copy: object registered", false);
  }
  const int fd = memfd_create("deferred-test", 0);
  Check("shared copy: memfd of 0x1170 bytes", fd >= 0 && ftruncate(fd, 0x1170) == 0);
  if (fd < 0) return;
  void* p = elf::MapLoadedMemory(image + kPage, 0x1170, PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_FIXED, fd, 0, true);
  Check("shared copy: MAP_SHARED|MAP_FIXED over the object", p == image + kPage);
  if (p != image + kPage) return;
  std::memset(p, 0x5A, 0x1170);
  uint8_t back[16] = {};
  Check("shared copy: msync writes it to the file",
        elf::SyncLoadedMemory(p, 0x1170, MS_SYNC) == 0 && pread(fd, back, 16, 0x1000) == 16 &&
            back[0] == 0x5A && back[15] == 0x5A);
  std::memset(p, 0x6B, 16);
  Check("shared copy: munmap writes it to the file",
        elf::UnmapLoadedMemory(p, 0x1170) == 0 && pread(fd, back, 16, 0) == 16 &&
            back[0] == 0x6B && back[15] == 0x6B);
  close(fd);
}

// An .eh_frame_hdr at `hdr` and its .eh_frame (a CIE at `cie`, then one FDE
// per function every 0x20 bytes), each FDE covering `range` bytes.
void WriteUnwindTable(uint8_t* image, uint64_t hdr, uint64_t cie, const uint64_t* fns, int count,
                      int32_t range) {
  auto write_u32 = [](uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); };
  auto write_i32 = [](uint8_t* p, int32_t v) { std::memcpy(p, &v, 4); };
  std::memset(image + cie, 0, 24);
  write_u32(image + cie + 0, 20);   // length
  write_u32(image + cie + 4, 0);    // CIE id
  image[cie + 8] = 1;               // version
  image[cie + 9] = 'z';
  image[cie + 10] = 'R';
  image[cie + 11] = '\0';
  image[cie + 12] = 1;              // code alignment
  image[cie + 13] = 0x78;           // data alignment (-8)
  image[cie + 14] = 16;             // return address register
  image[cie + 15] = 1;              // augmentation data length
  image[cie + 16] = 0x1B;           // DW_EH_PE_pcrel | DW_EH_PE_sdata4
  uint8_t* h = image + hdr;
  h[0] = 1;     // version
  h[1] = 0x1B;  // eh_frame_ptr_enc: pcrel | sdata4
  h[2] = 0x03;  // fde_count_enc: udata4
  h[3] = 0x3B;  // table_enc: datarel | sdata4
  write_i32(h + 4, static_cast<int32_t>(cie - (hdr + 4)));
  write_u32(h + 8, static_cast<uint32_t>(count));
  for (int i = 0; i < count; ++i) {
    const uint64_t fde_at = cie + 0x20 * (i + 1);
    uint8_t* fde = image + fde_at;
    std::memset(fde, 0, 20);
    write_u32(fde + 0, 16);
    write_u32(fde + 4, static_cast<uint32_t>((fde_at + 4) - cie));
    write_i32(fde + 8, 0);
    write_i32(fde + 12, range);
    write_i32(h + 12 + i * 8, static_cast<int32_t>(fns[i] - hdr));
    write_i32(h + 12 + i * 8 + 4, static_cast<int32_t>(fde_at - hdr));
  }
}

// Code encrypted in place (issue #510, IBM Trusteer's libtaz): FDEs describe
// pages 0-3 of the file bytes, which are ciphertext; the unpacker at 0x3800
// shares page 3 with the end of the ciphertext. Like libtaz's, it makes the
// ciphertext and its own page read-write-execute, decrypts and makes it all
// read-execute again; the "decryption" checks that no ciphertext byte was
// changed (an FDE of the ciphertext starts at 0x3000, in the unpacker's page,
// where its bytes decode as a %fs access).
uint8_t* g_encrypted_image;
std::vector<uint8_t> g_ciphertext;
bool g_unlocked, g_ciphertext_intact;
constexpr size_t kCipherEnd = 0x3800;

SYSV void UnlockEncrypted() {
  g_unlocked = elf::ProtectLoadedMemory(g_encrypted_image, 4 * kPage,
                                        PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
}

SYSV void DecryptEncrypted() {
  uint8_t* image = g_encrypted_image;
  g_ciphertext_intact = std::memcmp(image, g_ciphertext.data(), kCipherEnd) == 0;
  std::memset(image, 0xCC, kCipherEnd);  // the plaintext: two stack-guard functions
  std::memcpy(image + 0x200, kGuardCode.data(), kGuardCode.size());
  std::memcpy(image + 0x3200, kGuardCode.data(), kGuardCode.size());
  elf::ProtectLoadedMemory(image, 4 * kPage, PROT_READ | PROT_EXEC);
}

void TestEncryptedInPlace() {
  uint8_t* image = MapImage(5);
  if (image == nullptr) return Check("encrypted: image mapped", false);
  g_encrypted_image = image;
  std::memset(image, 0xCC, 5 * kPage);
  uint64_t s = 0x9E3779B97F4A7C15ull;  // xorshift64*: bytes that look random
  for (size_t i = 0; i < kCipherEnd; i += 8) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    const uint64_t k = s * 0x2545F4914F6CDD1Dull;
    std::memcpy(image + i, &k, 8);
  }
  std::memcpy(image + 0x3000, kGuardCode.data(), kGuardCode.size());
  g_ciphertext.assign(image, image + kCipherEnd);
  // push %rbx; call UnlockEncrypted; mov %fs:0x28,%rbx; call DecryptEncrypted;
  // mov %rbx,%rax; pop %rbx; ret
  std::vector<uint8_t> unpacker = {0x53, 0x48, 0xB8};
  auto address = [&](void (SYSV* fn)()) {
    const auto a = reinterpret_cast<uint64_t>(fn);
    unpacker.insert(unpacker.end(), reinterpret_cast<const uint8_t*>(&a),
                    reinterpret_cast<const uint8_t*>(&a) + 8);
  };
  address(UnlockEncrypted);
  unpacker.insert(unpacker.end(), {0xFF, 0xD0, 0x64, 0x48, 0x8B, 0x1C, 0x25, 0x28, 0, 0, 0,
                                   0x48, 0xB8});
  address(DecryptEncrypted);
  unpacker.insert(unpacker.end(), {0xFF, 0xD0, 0x48, 0x89, 0xD8, 0x5B, 0xC3});
  std::memcpy(image + kCipherEnd, unpacker.data(), unpacker.size());
  // An FDE every 0x200 bytes, the unpacker's included; the tables in page 4.
  uint64_t fns[29];
  for (int i = 0; i < 29; ++i) fns[i] = 0x200 * i;
  WriteUnwindTable(image, 4 * kPage, 4 * kPage + 0x400, fns, 29, 0x200);
  std::vector<uint8_t> before(image, image + 4 * kPage);

  FakeFile file(5, 5, 4 * kPage);
  elf::FsRewriteStats stats;
  std::string error;
  bool ok = elf::RewriteFsAccesses("deferred-test-encrypted", file.bytes.data(), file.bytes.size(),
                                   image, image, 5 * kPage, &stats, &error);
  Check("encrypted: detected (FDE-covered bytes look random)",
        ok && stats.used_fdes && stats.self_unpacking);
  Check("encrypted: no byte rewritten at load",
        std::memcmp(image, before.data(), before.size()) == 0);
  if (!ok || !stats.self_unpacking || mprotect(image, 5 * kPage, PROT_READ | PROT_EXEC) != 0) {
    return;
  }
  Check("encrypted: DeferUnpackedCode",
        elf::DeferUnpackedCode("deferred-test-encrypted", file.bytes.data(), image, &error));
  const int64_t guard = reinterpret_cast<Fn>(image + kCipherEnd)(0);
  Check("encrypted: the unpacker made its own page read-write-execute", g_unlocked);
  Check("encrypted: the ciphertext in the unpacker's page is not rewritten",
        g_ciphertext_intact);
  Check("encrypted: the unpacker's own %fs:0x28 read reads the TEB", guard == TebSelf());
  Check("encrypted: decrypted code reads the TEB (rewritten as it runs)",
        reinterpret_cast<Fn>(image + 0x200)(0) == TebSelf() &&
            reinterpret_cast<Fn>(image + 0x3200)(0) == TebSelf());
}

void TestFdeInlineDataNotSwept() {
  uint8_t* image = MapImage(1);
  if (image == nullptr) return Check("fde inline data: image mapped", false);
  std::memset(image, 0x90, kPage);

  const uint8_t inline_data[] = {
      0x64, 0x48, 0x8B, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00,  // %fs:0x28
      0x64, 0x48, 0x8B, 0x04, 0x25, 0x34, 0x12, 0x00, 0x00,  // %fs:0x1234
      0x64, 0x65, 0x90,                                      // 0x64 0x65 ...
      0x0F, 0x05,                                            // syscall
  };

  // Function 1 at 0x100: mov %fs:0x28,%rax; ret; <inline_data>
  constexpr uint64_t kFn1 = 0x100;
  std::memcpy(image + kFn1, kGuardCode.data(), kGuardCode.size());
  std::memcpy(image + kFn1 + kGuardCode.size(), inline_data, sizeof(inline_data));

  // Function 2 at 0x200: mov %fs:0x28,%rax; hlt; <inline_data>
  constexpr uint64_t kFn2 = 0x200;
  std::memcpy(image + kFn2, kGuardCode.data(), kGuardCode.size() - 1);
  image[kFn2 + kGuardCode.size() - 1] = 0xF4;  // hlt
  std::memcpy(image + kFn2 + kGuardCode.size(), inline_data, sizeof(inline_data));

  // Function 3 at 0x300: jmp +2; <0x64 0x65>; mov %fs:0x28,%rax; ret; <inline_data>
  constexpr uint64_t kFn3 = 0x300;
  image[kFn3 + 0] = 0xEB;
  image[kFn3 + 1] = 0x02;
  image[kFn3 + 2] = 0x64;
  image[kFn3 + 3] = 0x65;
  std::memcpy(image + kFn3 + 4, kGuardCode.data(), kGuardCode.size());
  std::memcpy(image + kFn3 + 4 + kGuardCode.size(), inline_data, sizeof(inline_data));

  // .eh_frame_hdr at 0x800, its CIE at 0x900 and 3 FDEs at 0x920, 0x940, 0x960.
  constexpr uint64_t kHdr = 0x800;
  const uint64_t fns[3] = {kFn1, kFn2, kFn3};
  WriteUnwindTable(image, kHdr, 0x900, fns, 3, 0x80);

  FakeFile file(1, 1, kHdr);
  elf::FsRewriteStats stats;
  std::string error;
  bool ok = elf::RewriteFsAccesses("fde-inline-data-test", file.bytes.data(), file.bytes.size(),
                                   image, image, kPage, &stats, &error);
  Check("fde inline data: rewrite succeeds", ok);
  Check("fde inline data: used_fdes=true and no traps/syscalls",
        stats.used_fdes && !stats.self_unpacking && stats.trapped == 0 && stats.syscalls == 0 &&
            stats.stack_guard == 3);
  Check("fde inline data: reachable code before ret/hlt/jmp rewritten",
        image[kFn1] == 0x65 && image[kFn2] == 0x65 && image[kFn3 + 4] == 0x65);
  Check("fde inline data: bytes after ret untouched",
        std::memcmp(image + kFn1 + kGuardCode.size(), inline_data, sizeof(inline_data)) == 0);
  Check("fde inline data: bytes after hlt untouched",
        std::memcmp(image + kFn2 + kGuardCode.size(), inline_data, sizeof(inline_data)) == 0);
  Check("fde inline data: gap after jmp and bytes after ret untouched",
        image[kFn3 + 2] == 0x64 && image[kFn3 + 3] == 0x65 &&
            std::memcmp(image + kFn3 + 4 + kGuardCode.size(), inline_data, sizeof(inline_data)) ==
                0);
}

// Switch dispatch through a PIC jump table in a read-only segment: the cases
// are reached only through the table. The bounds check gives the number of
// entries; the word after the table is not an entry, and its target (inline
// FS-like bytes) is left alone, as are the bytes after the indirect jump.
void TestFdeJumpTables() {
  uint8_t* image = MapImage(2);
  if (image == nullptr) return Check("jump table: image mapped", false);
  std::memset(image, 0xCC, 2 * kPage);
  const uint8_t fs_like[] = {0x64, 0x48, 0x8B, 0x04, 0x25, 0x34, 0x12, 0x00, 0x00};
  auto put = [&](uint64_t at, std::vector<uint8_t> bytes) {
    std::memcpy(image + at, bytes.data(), bytes.size());
  };
  auto rel32 = [](uint64_t next, uint64_t to) {
    const int32_t d = static_cast<int32_t>(static_cast<int64_t>(to) - static_cast<int64_t>(next));
    std::vector<uint8_t> b(4);
    std::memcpy(b.data(), &d, 4);
    return b;
  };
  auto entry = [&](uint64_t table, int i, uint64_t to) {
    const int32_t d = static_cast<int32_t>(static_cast<int64_t>(to) - static_cast<int64_t>(table));
    std::memcpy(image + table + 4 * i, &d, 4);
  };
  constexpr uint64_t kTable1 = 0x1000, kTable2 = 0x1100;

  // 0x100: cmp $2,%edi; ja 0x140; mov %edi,%eax; lea T1(%rip),%rcx;
  //        movslq (%rcx,%rax,4),%rax; add %rcx,%rax; jmp *%rax; <fs-like>
  put(0x100, {0x83, 0xFF, 0x02, 0x77, 0x3B, 0x89, 0xF8, 0x48, 0x8D, 0x0D});
  put(0x10A, rel32(0x10E, kTable1));
  put(0x10E, {0x48, 0x63, 0x04, 0x81, 0x48, 0x01, 0xC8, 0xFF, 0xE0});
  put(0x117, {std::begin(fs_like), std::end(fs_like)});
  put(0x120, kGuardCode);
  put(0x130, kGuardCode);
  put(0x140, {0x31, 0xC0, 0xC3});  // default: xor %eax,%eax; ret
  put(0x150, kGuardCode);
  put(0x160, {std::begin(fs_like), std::end(fs_like)});
  entry(kTable1, 0, 0x120);
  entry(kTable1, 1, 0x130);
  entry(kTable1, 2, 0x150);
  entry(kTable1, 3, 0x160);  // past the 3 checked entries

  // 0x200: lea T2(%rip),%rcx (hoisted); jmp 0x210
  // 0x210: cmp $1,%edi; ja 0x240; mov %edi,%eax; movslq (%rcx,%rax,4),%rax;
  //        add %rcx,%rax; jmp *%rax
  put(0x200, {0x48, 0x8D, 0x0D});
  put(0x203, rel32(0x207, kTable2));
  put(0x207, {0xEB, 0x07});
  put(0x210, {0x83, 0xFF, 0x01, 0x77, 0x2B, 0x89, 0xF8, 0x48, 0x63, 0x04, 0x81, 0x48, 0x01,
              0xC8, 0xFF, 0xE0});
  put(0x220, kGuardCode);
  put(0x230, kGuardCode);
  put(0x240, {0x31, 0xC0, 0xC3});
  entry(kTable2, 0, 0x220);
  entry(kTable2, 1, 0x230);

  constexpr uint64_t kHdr = 0x800;
  const uint64_t fns[2] = {0x100, 0x200};
  WriteUnwindTable(image, kHdr, 0x900, fns, 2, 0x80);

  // An executable page of code, then a read-only page holding the tables.
  alignas(Elf64_Ehdr) std::array<uint8_t, sizeof(Elf64_Ehdr) + 3 * sizeof(Elf64_Phdr)> file{};
  auto* header = reinterpret_cast<Elf64_Ehdr*>(file.data());
  header->e_phoff = sizeof(Elf64_Ehdr);
  header->e_phnum = 3;
  auto* segment = reinterpret_cast<Elf64_Phdr*>(file.data() + header->e_phoff);
  segment[0].p_type = PT_LOAD;
  segment[0].p_flags = PF_R | PF_X;
  segment[0].p_filesz = segment[0].p_memsz = kPage;
  segment[1].p_type = PT_LOAD;
  segment[1].p_flags = PF_R;
  segment[1].p_vaddr = segment[1].p_offset = kPage;
  segment[1].p_filesz = segment[1].p_memsz = kPage;
  segment[2].p_type = PT_GNU_EH_FRAME;
  segment[2].p_flags = PF_R;
  segment[2].p_vaddr = kHdr;
  segment[2].p_memsz = segment[2].p_filesz = 16;

  elf::FsRewriteStats stats;
  std::string error;
  bool ok = elf::RewriteFsAccesses("jump-table-test", file.data(), file.size(), image, image,
                                   2 * kPage, &stats, &error);
  Check("jump table: rewrite succeeds", ok);
  Check("jump table: the 5 cases' stack guards and nothing else",
        stats.used_fdes && stats.stack_guard == 5 && stats.trapped == 0 && stats.stubbed == 0);
  Check("jump table: cases reached only through the tables rewritten",
        image[0x120] == 0x65 && image[0x130] == 0x65 && image[0x150] == 0x65 &&
            image[0x220] == 0x65 && image[0x230] == 0x65);
  Check("jump table: bytes after the indirect jump untouched",
        std::memcmp(image + 0x117, fs_like, sizeof(fs_like)) == 0);
  Check("jump table: target past the checked entries untouched",
        std::memcmp(image + 0x160, fs_like, sizeof(fs_like)) == 0);
  if (!ok || mprotect(image, kPage, PROT_READ | PROT_EXEC) != 0) return;
  Check("jump table: a case reads the guard (TEB self)",
        reinterpret_cast<Fn>(image + 0x100)(2) == TebSelf() &&
            reinterpret_cast<Fn>(image + 0x200)(1) == TebSelf());
}

// An exception landing pad (from the LSDA's call-site table in
// .gcc_except_table) is entered by the unwinder, never by a branch.
void TestFdeLandingPad() {
  uint8_t* image = MapImage(1);
  if (image == nullptr) return Check("landing pad: image mapped", false);
  std::memset(image, 0xCC, kPage);
  auto u32 = [&](uint64_t at, uint32_t v) { std::memcpy(image + at, &v, 4); };
  auto i32 = [&](uint64_t at, int64_t v) {
    const int32_t w = static_cast<int32_t>(v);
    std::memcpy(image + at, &w, 4);
  };
  const uint8_t fs_like[] = {0x64, 0x48, 0x8B, 0x04, 0x25, 0x34, 0x12, 0x00, 0x00};
  image[0x100] = 0xC3;  // the function: ret, then data, then its landing pad
  std::memcpy(image + 0x101, fs_like, sizeof(fs_like));
  std::memcpy(image + 0x110, kGuardCode.data(), kGuardCode.size());

  // CIE "zLR" at 0x900: LSDA and FDE pointers pcrel | sdata4.
  std::memset(image + 0x900, 0, 0x40);
  u32(0x900, 20);
  u32(0x904, 0);
  image[0x908] = 1;
  std::memcpy(image + 0x909, "zLR", 4);
  image[0x90D] = 1;     // code alignment
  image[0x90E] = 0x78;  // data alignment (-8)
  image[0x90F] = 16;    // return address register
  image[0x910] = 2;     // augmentation data length
  image[0x911] = 0x1B;  // L
  image[0x912] = 0x1B;  // R
  // FDE at 0x920 for [0x100, 0x140), its LSDA at 0xA00.
  u32(0x920, 20);
  u32(0x924, 0x924 - 0x900);
  i32(0x92C, 0x40);
  image[0x930] = 4;
  i32(0x931, 0xA00 - 0x931);
  // LSDA: no LPStart, no type table, ULEB call sites: [0, 1) lands at +0x10.
  const uint8_t lsda[] = {0xFF, 0xFF, 0x01, 4, 0x00, 0x01, 0x10, 0x00};
  std::memcpy(image + 0xA00, lsda, sizeof(lsda));
  // .eh_frame_hdr at 0x800.
  image[0x800] = 1;
  image[0x801] = 0x1B;
  image[0x802] = 0x03;
  image[0x803] = 0x3B;
  i32(0x804, 0x900 - 0x804);
  u32(0x808, 1);
  i32(0x80C, 0x100 - 0x800);
  i32(0x810, 0x920 - 0x800);

  FakeFile file(1, 1, 0x800);
  elf::FsRewriteStats stats;
  std::string error;
  bool ok = elf::RewriteFsAccesses("landing-pad-test", file.bytes.data(), file.bytes.size(), image,
                                   image, kPage, &stats, &error);
  Check("landing pad: rewrite succeeds", ok);
  Check("landing pad: its stack guard rewritten, nothing else",
        stats.used_fdes && stats.stack_guard == 1 && stats.trapped == 0 && image[0x110] == 0x65);
  Check("landing pad: data after the return untouched",
        std::memcmp(image + 0x101, fs_like, sizeof(fs_like)) == 0);
}

}  // namespace

int main() {
  elf::SetRawSyscallHandler(RawHandler);
  TestLoadTimeSyscall();
  TestRunTimeCode();
  TestSelfUnpacking();
  TestEncryptedInPlace();
  TestSharedCopy();
  TestFdeInlineDataNotSwept();
  TestFdeJumpTables();
  TestFdeLandingPad();
  if (failures == 0) {
    std::printf("\nelf_deferred_code_test all passed\n");
  } else {
    std::printf("\n%d check(s) failed\n", failures);
  }
  return failures == 0 ? 0 : 1;
}
