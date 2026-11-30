// linux-vdso.so.1 for arm64 guest code (arm64_vdso.h, docs/arm64.md "vDSO").
//
// The image is what arch/arm64/kernel/vdso builds, less the vvar data its
// functions read: an ET_DYN object linked at 0 with one PT_LOAD and a
// PT_DYNAMIC, a SysV symbol hash (the kernel links it --hash-style=sysv),
// version definitions (LINUX_2.6.39) and section headers, so dynamic-section
// and section-header readers both find the symbols. Each function is the
// system call the kernel's vDSO itself makes when it cannot answer from vvar,
// so it is position-independent and runs as well from a copy.
#include "gesher/arm64_vdso.h"

#include <elf.h>

#include <cstdlib>
#include <cstring>
#include <string>

namespace gesher::arm64 {
namespace {

// The ELF hash (DT_HASH buckets, vd_hash).
uint32_t ElfHash(const char* name) {
  uint32_t h = 0;
  for (const auto* p = reinterpret_cast<const unsigned char*>(name); *p != 0; ++p) {
    h = (h << 4) + *p;
    const uint32_t g = h & 0xf0000000u;
    if (g != 0) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

size_t Align(size_t value, size_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

constexpr uint32_t MovX8(uint32_t imm16) { return 0xd2800008u | (imm16 << 5); }  // movz x8, #imm
constexpr uint32_t kSvc0 = 0xd4000001u;                                          // svc #0
constexpr uint32_t kRet = 0xd65f03c0u;                                           // ret
constexpr uint32_t kNop = 0xd503201fu;                                           // nop

struct Function {
  const char* name;
  uint32_t syscall;  // arm64 (generic) number
  bool returns;      // rt_sigreturn does not
};
// arch/arm64/kernel/vdso/vdso.lds.S's VERSION block.
constexpr Function kFunctions[] = {
    {"__kernel_rt_sigreturn", 139, false},
    {"__kernel_gettimeofday", 169, true},
    {"__kernel_clock_gettime", 113, true},
    {"__kernel_clock_getres", 114, true},
};
constexpr size_t kFunctionCount = sizeof(kFunctions) / sizeof(kFunctions[0]);
constexpr size_t kSymbolCount = 1 + kFunctionCount;  // index 0 is STN_UNDEF
constexpr char kSoname[] = "linux-vdso.so.1";
constexpr char kVersion[] = "LINUX_2.6.39";

enum Section : uint16_t {
  kNull, kHash, kDynsym, kDynstr, kVersym, kVerdef, kDynamic, kText, kShstrtab, kSectionCount
};
constexpr int kProgramHeaders = 2;
constexpr int kDynamicEntries = 10;

uint32_t AddString(std::string* table, const char* s) {
  const auto offset = static_cast<uint32_t>(table->size());
  table->append(s);
  table->push_back('\0');
  return offset;
}

template <typename T>
void Put(uint8_t* out, size_t offset, const T& value) {
  std::memcpy(out + offset, &value, sizeof(value));
}

}  // namespace

void BuildVdsoImage(uint8_t* out, size_t* text_offset, size_t* text_size) {
  std::memset(out, 0, kVdsoImageSize);

  std::string dynstr(1, '\0');
  const uint32_t soname = AddString(&dynstr, kSoname);
  const uint32_t version = AddString(&dynstr, kVersion);
  uint32_t symbol_names[kSymbolCount] = {};
  for (size_t i = 0; i < kFunctionCount; ++i) symbol_names[i + 1] = AddString(&dynstr, kFunctions[i].name);

  std::string shstrtab(1, '\0');
  uint32_t section_names[kSectionCount] = {};
  const char* const kSectionNames[kSectionCount] = {
      "", ".hash", ".dynsym", ".dynstr", ".gnu.version", ".gnu.version_d", ".dynamic", ".text",
      ".shstrtab"};
  for (int i = 1; i < kSectionCount; ++i) section_names[i] = AddString(&shstrtab, kSectionNames[i]);

  // Layout: each part at its own alignment, in file (= virtual address) order.
  size_t offset = sizeof(Elf64_Ehdr);
  const size_t phoff = offset;
  offset += kProgramHeaders * sizeof(Elf64_Phdr);
  const size_t hash = offset = Align(offset, 8);
  const size_t hash_size = (2 + 1 + kSymbolCount) * sizeof(uint32_t);  // nbucket = 1
  offset += hash_size;
  const size_t dynsym = offset = Align(offset, 8);
  offset += kSymbolCount * sizeof(Elf64_Sym);
  const size_t dynstr_offset = offset;
  offset += dynstr.size();
  const size_t versym = offset = Align(offset, 2);
  offset += kSymbolCount * sizeof(Elf64_Half);
  const size_t verdef = offset = Align(offset, 4);
  const size_t verdef_size = 2 * (sizeof(Elf64_Verdef) + sizeof(Elf64_Verdaux));
  offset += verdef_size;
  const size_t dynamic = offset = Align(offset, 8);
  const size_t dynamic_size = kDynamicEntries * sizeof(Elf64_Dyn);
  offset += dynamic_size;
  const size_t text = offset = Align(offset, 16);
  uint64_t symbol_values[kSymbolCount] = {}, symbol_sizes[kSymbolCount] = {};
  for (size_t i = 0; i < kFunctionCount; ++i) {
    const Function& f = kFunctions[i];
    // As the kernel's sigreturn trampoline, a nop before the symbol (unwinders
    // look one instruction back from a return address).
    if (!f.returns) {
      Put(out, offset, kNop);
      offset += 4;
    }
    symbol_values[i + 1] = offset;
    Put(out, offset, MovX8(f.syscall));
    Put(out, offset + 4, kSvc0);
    offset += 8;
    if (f.returns) {
      Put(out, offset, kRet);
      offset += 4;
    }
    symbol_sizes[i + 1] = offset - symbol_values[i + 1];
    // rt_sigreturn does not return on Linux. Here the system call fails
    // (ENOSYS: Gesher delivers guest signals without it), so the word after
    // it is the image's zero fill, UDF #0, which ends the process as a guest
    // fault instead of running on into the next function (whose system call
    // would take -ENOSYS in X0 as its pointer).
    if (!f.returns) offset += 4;
  }
  const size_t text_end = offset;
  const size_t shstrtab_offset = offset;
  offset += shstrtab.size();
  const size_t shoff = offset = Align(offset, 8);
  offset += kSectionCount * sizeof(Elf64_Shdr);
  if (offset > kVdsoImageSize) std::abort();  // a layout change that no longer fits a page
  const size_t image_size = offset;            // PT_LOAD covers it all, as the kernel maps it all

  Elf64_Ehdr ehdr = {};
  std::memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
  ehdr.e_ident[EI_CLASS] = ELFCLASS64;
  ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
  ehdr.e_ident[EI_VERSION] = EV_CURRENT;
  ehdr.e_ident[EI_OSABI] = ELFOSABI_NONE;
  ehdr.e_type = ET_DYN;
  ehdr.e_machine = EM_AARCH64;
  ehdr.e_version = EV_CURRENT;
  ehdr.e_phoff = phoff;
  ehdr.e_shoff = shoff;
  ehdr.e_ehsize = sizeof(Elf64_Ehdr);
  ehdr.e_phentsize = sizeof(Elf64_Phdr);
  ehdr.e_phnum = kProgramHeaders;
  ehdr.e_shentsize = sizeof(Elf64_Shdr);
  ehdr.e_shnum = kSectionCount;
  ehdr.e_shstrndx = kShstrtab;
  Put(out, 0, ehdr);

  Elf64_Phdr load = {};
  load.p_type = PT_LOAD;
  load.p_flags = PF_R | PF_X;
  load.p_filesz = load.p_memsz = image_size;
  load.p_align = 0x1000;
  Put(out, phoff, load);
  Elf64_Phdr dyn = {};
  dyn.p_type = PT_DYNAMIC;
  dyn.p_flags = PF_R;
  dyn.p_offset = dyn.p_vaddr = dyn.p_paddr = dynamic;
  dyn.p_filesz = dyn.p_memsz = dynamic_size;
  dyn.p_align = 8;
  Put(out, phoff + sizeof(Elf64_Phdr), dyn);

  // One bucket: it holds the last symbol, and each chain entry the one before.
  uint32_t words[2 + 1 + kSymbolCount] = {1, kSymbolCount, kSymbolCount - 1};
  for (size_t i = 1; i < kSymbolCount; ++i) words[3 + i] = static_cast<uint32_t>(i - 1);
  std::memcpy(out + hash, words, hash_size);

  for (size_t i = 1; i < kSymbolCount; ++i) {
    Elf64_Sym sym = {};
    sym.st_name = symbol_names[i];
    sym.st_info = static_cast<unsigned char>((STB_GLOBAL << 4) | STT_FUNC);
    sym.st_shndx = kText;
    sym.st_value = symbol_values[i];
    sym.st_size = symbol_sizes[i];
    Put(out, dynsym + i * sizeof(Elf64_Sym), sym);
  }
  std::memcpy(out + dynstr_offset, dynstr.data(), dynstr.size());
  for (size_t i = 1; i < kSymbolCount; ++i) {
    Put(out, versym + i * sizeof(Elf64_Half), static_cast<Elf64_Half>(2));  // LINUX_2.6.39
  }

  const size_t def_size = sizeof(Elf64_Verdef) + sizeof(Elf64_Verdaux);
  Elf64_Verdef base_def = {};
  base_def.vd_version = VER_DEF_CURRENT;
  base_def.vd_flags = VER_FLG_BASE;
  base_def.vd_ndx = 1;
  base_def.vd_cnt = 1;
  base_def.vd_hash = ElfHash(kSoname);
  base_def.vd_aux = sizeof(Elf64_Verdef);
  base_def.vd_next = static_cast<Elf64_Word>(def_size);
  Put(out, verdef, base_def);
  Put(out, verdef + sizeof(Elf64_Verdef), Elf64_Verdaux{soname, 0});
  Elf64_Verdef version_def = base_def;
  version_def.vd_flags = 0;
  version_def.vd_ndx = 2;
  version_def.vd_hash = ElfHash(kVersion);
  version_def.vd_next = 0;
  Put(out, verdef + def_size, version_def);
  Put(out, verdef + def_size + sizeof(Elf64_Verdef), Elf64_Verdaux{version, 0});

  const Elf64_Dyn entries[kDynamicEntries] = {
      {DT_SONAME, {soname}},
      {DT_HASH, {hash}},
      {DT_STRTAB, {dynstr_offset}},
      {DT_SYMTAB, {dynsym}},
      {DT_STRSZ, {dynstr.size()}},
      {DT_SYMENT, {sizeof(Elf64_Sym)}},
      {DT_VERSYM, {versym}},
      {DT_VERDEF, {verdef}},
      {DT_VERDEFNUM, {2}},
      {DT_NULL, {0}},
  };
  std::memcpy(out + dynamic, entries, sizeof(entries));
  std::memcpy(out + shstrtab_offset, shstrtab.data(), shstrtab.size());

  auto section = [&](Section index, uint32_t type, uint64_t flags, size_t at, size_t size,
                     uint32_t link, uint32_t info, uint64_t align, uint64_t entsize) {
    Elf64_Shdr shdr = {};
    shdr.sh_name = section_names[index];
    shdr.sh_type = type;
    shdr.sh_flags = flags;
    shdr.sh_addr = (flags & SHF_ALLOC) != 0 ? at : 0;
    shdr.sh_offset = at;
    shdr.sh_size = size;
    shdr.sh_link = link;
    shdr.sh_info = info;
    shdr.sh_addralign = align;
    shdr.sh_entsize = entsize;
    Put(out, shoff + index * sizeof(Elf64_Shdr), shdr);
  };
  section(kHash, SHT_HASH, SHF_ALLOC, hash, hash_size, kDynsym, 0, 8, 4);
  section(kDynsym, SHT_DYNSYM, SHF_ALLOC, dynsym, kSymbolCount * sizeof(Elf64_Sym), kDynstr, 1, 8,
          sizeof(Elf64_Sym));
  section(kDynstr, SHT_STRTAB, SHF_ALLOC, dynstr_offset, dynstr.size(), 0, 0, 1, 0);
  section(kVersym, SHT_GNU_versym, SHF_ALLOC, versym, kSymbolCount * sizeof(Elf64_Half), kDynsym, 0,
          2, 2);
  section(kVerdef, SHT_GNU_verdef, SHF_ALLOC, verdef, verdef_size, kDynstr, 2, 4, 0);
  section(kDynamic, SHT_DYNAMIC, SHF_ALLOC | SHF_WRITE, dynamic, dynamic_size, kDynstr, 0, 8,
          sizeof(Elf64_Dyn));
  section(kText, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, text, text_end - text, 0, 0, 16, 0);
  section(kShstrtab, SHT_STRTAB, 0, shstrtab_offset, shstrtab.size(), 0, 0, 1, 0);

  *text_offset = text;
  *text_size = text_end - text;
}

}  // namespace gesher::arm64
