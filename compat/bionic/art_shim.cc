// gesher: the stand-in libart.so: the x86-64 ART symbol layer for code that
// hooks ART by symbol (frameworks and packers), and the arm64 stand-ins for
// packers (gesher/art_shim.h, docs/decisions/0086-packer-art-hooks.md,
// docs/decisions/0098-art-symbol-layer.md).

#include <gesher/art_shim.h>

#include <gesher/elf_loader.h>

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef EM_AARCH64
#define EM_AARCH64 183
#endif

namespace gesher::bionic {

const char kArtLoadClassSymbol[] =
    "_ZN3art11ClassLinker9LoadClassEPNS_6ThreadERKNS_7DexFileERKNS_3dex8ClassDefENS_"
    "6HandleINS_6mirror5ClassEEE";

namespace {

// The hookable function: an ordinary System V prologue and epilogue around
// two long NOPs, and nothing else. An inline hook replaces its first bytes
// with a jump (5 or 14 bytes) and runs the instructions it displaced from a
// trampoline before jumping back; every instruction here is position
// independent, so displaced ones run anywhere, and the prologue ends on an
// instruction boundary at 13 bytes, the NOPs past it at 21 and 29.
constexpr uint8_t kLoadClassCode[] = {
    0x55,                                            // push rbp
    0x48, 0x89, 0xe5,                                // mov rbp, rsp
    0x53,                                            // push rbx
    0x41, 0x54,                                      // push r12
    0x41, 0x55,                                      // push r13
    0x41, 0x56,                                      // push r14
    0x41, 0x57,                                      // push r15
    0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,  // nop dword [rax+rax*1+0]
    0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,  // nop dword [rax+rax*1+0]
    0x41, 0x5f,                                      // pop r15
    0x41, 0x5e,                                      // pop r14
    0x41, 0x5d,                                      // pop r13
    0x41, 0x5c,                                      // pop r12
    0x5b,                                            // pop rbx
    0x5d,                                            // pop rbp
    0xc3,                                            // ret
};

constexpr char kSoname[] = "libart.so";
constexpr char kDexFileSoname[] = "libdexfile.so";
constexpr size_t kPage = 4096;
// A stand-in directory untouched this long is no longer being written or
// loaded by a process starting up; a longer-running one keeps its files mapped.
constexpr std::chrono::seconds kArtShimPruneAge{24 * 60 * 60};

uint32_t GnuHash(const char* name) {
  uint32_t h = 5381;
  for (const auto* p = reinterpret_cast<const uint8_t*>(name); *p != 0; ++p) h += (h << 5) + *p;
  return h;
}

// Appends `size` bytes at an `align`ed offset of `out`; returns the offset.
size_t Append(std::vector<uint8_t>* out, const void* data, size_t size, size_t align) {
  while (out->size() % align != 0) out->push_back(0);
  const size_t offset = out->size();
  const auto* bytes = static_cast<const uint8_t*>(data);
  out->insert(out->end(), bytes, bytes + size);
  return offset;
}

template <typename T>
void Put(std::vector<uint8_t>* out, size_t offset, const T& value) {
  std::memcpy(out->data() + offset, &value, sizeof(T));
}

std::string Base(const char* path) {
  std::string s(path);
  const size_t slash = s.find_last_of("/\\");
  return slash == std::string::npos ? s : s.substr(slash + 1);
}

bool ReadFile(const std::string& path, std::string* data) {
  const int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  data->clear();
  char buf[4096];
  for (;;) {
    const int n = static_cast<int>(read(fd, buf, sizeof(buf)));
    if (n < 0) {
      close(fd);
      return false;
    }
    if (n == 0) break;
    data->append(buf, static_cast<size_t>(n));
  }
  close(fd);
  return true;
}

// A directory per image set, under the stand-ins' directory: its machine and a
// 64-bit FNV-1a of its contents, so a process that has an older stand-in
// mapped keeps it and a file is never rewritten while mapped.
std::string ImageDirectory(const char* kind, const std::string& image,
                           const std::string& more = std::string()) {
  uint64_t fnv = 14695981039346656037ull;
  for (unsigned char c : image) fnv = (fnv ^ c) * 1099511628211ull;
  for (unsigned char c : more) fnv = (fnv ^ c) * 1099511628211ull;
  char hash[17];
  std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(fnv));
  return std::string(kind) + "-" + hash;
}

bool IsHexName(const std::string& name, size_t from, size_t digits) {
  if (name.size() != from + digits) return false;
  for (size_t i = from; i < name.size(); ++i) {
    if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
  }
  return true;
}


// mkdir -p.
void MakeDirectories(const std::string& dir) {
  for (size_t i = 1; i <= dir.size(); ++i) {
    if (i == dir.size() || dir[i] == '/' || dir[i] == '\\') {
      const std::string part = dir.substr(0, i);
      if (!part.empty() && part.back() != ':') mkdir(part.c_str(), 0755);
    }
  }
}

// The stand-in directory `dir` is in use: its last-write time becomes now, so
// that another Gesher's PruneArtShimDirectories, which goes by that time,
// does not take it for an abandoned one while this process loads from it
// (reusing a directory writes nothing into it). A failure is ignored.
void MarkDirectoryUsed(const std::string& dir) {
  std::error_code ignored;
  std::filesystem::last_write_time(std::filesystem::path(dir),
                                   std::filesystem::file_time_type::clock::now(), ignored);
}

// Makes `path` hold exactly `image`: an existing file with these bytes is used
// as it is (another process may have it mapped); otherwise the bytes go to a
// file of this process and are renamed into place.
bool WriteOnce(const std::string& path, const std::string& image, std::string* error) {
  std::string existing;
  if (ReadFile(path, &existing) && existing == image) return true;
  const std::string temp = path + "." + std::to_string(getpid()) + ".tmp";
  const int fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    *error = "cannot create " + temp + ": " + std::strerror(errno);
    return false;
  }
  const bool written = write(fd, image.data(), static_cast<unsigned>(image.size())) ==
                       static_cast<int>(image.size());
  close(fd);
  if (!written) {
    unlink(temp.c_str());
    *error = "cannot write " + temp;
    return false;
  }
  if (rename(temp.c_str(), path.c_str()) != 0) {
    // Another process put it there first (or holds an old one mapped): use it
    // if it is this image.
    unlink(temp.c_str());
    if (ReadFile(path, &existing) && existing == image) return true;
    *error = "cannot create " + path + ": " + std::strerror(errno);
    return false;
  }
  return true;
}

}  // namespace

uint16_t ArtHookingPackerMachine(const char* path) {
  if (path == nullptr) return 0;
  const std::string base = Base(path);
  if (base == "libexec.so" || base == "libexecmain.so" || base == "libexec_x86.so" ||
      base == "libexecmain_x86.so") {
    return EM_X86_64;
  }
  // x86-64 NetEase Yidun is not covered: it needs OpenCommon and the Runtime
  // functions, which only the arm64 stand-in has.
  if (base == "libnesec.so") return EM_AARCH64;
  return 0;
}

bool IsArtHookingPacker(const char* path) { return ArtHookingPackerMachine(path) != 0; }

const char kArtShimKindX86_64[] = "x86_64";
const char kArtShimKindArm64[] = "arm64";

void PruneArtShimDirectories(const std::string& dir, const std::string& keep,
                             std::chrono::seconds min_age) {
  namespace fs = std::filesystem;
  const size_t dash = keep.find('-');
  if (dash == std::string::npos) return;
  const std::string kind = keep.substr(0, dash + 1);
  std::error_code ec;
  const auto now = fs::file_time_type::clock::now();
  std::vector<fs::path> stale;
  for (fs::directory_iterator it(fs::path(dir), ec), end; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    // This kind's other images, and the 32-bit names every kind used before.
    if (name == keep || !(IsHexName(name, 0, 8) ||
                          (name.compare(0, kind.size(), kind) == 0 &&
                           IsHexName(name, kind.size(), 16)))) {
      continue;
    }
    std::error_code type_error;
    if (!it->is_directory(type_error) || type_error) continue;
    std::error_code time_error;
    const auto written = fs::last_write_time(it->path(), time_error);
    if (time_error || now - written < min_age) continue;
    stale.push_back(it->path());
  }
  for (const fs::path& sub : stale) {
    // Another process may have started using it since the listing (it marks
    // the directory used before loading from it): look again just before.
    std::error_code time_error;
    const auto written = fs::last_write_time(sub, time_error);
    if (time_error || fs::file_time_type::clock::now() - written < min_age) continue;
    // A file another process has mapped cannot be deleted (Windows): it and
    // its directory stay, to be pruned by a later process.
    std::error_code ignored;
    for (fs::directory_iterator it(sub, ignored), end; !ignored && it != end; it.increment(ignored)) {
      std::error_code each;
      fs::remove(it->path(), each);
    }
    fs::remove(sub, ignored);
  }
}

// --- the x86-64 ART symbol layer (ADR 0098) ----------------------------------

const ArtLayerSymbol kArtLayerSymbols[] = {
    // Hooked by frameworks; ART calls them through the stand-in once patched.
    {"_ZN3art6mirror5Class9SetStatusENS_6HandleIS1_EENS_11ClassStatusEPNS_6ThreadE",
     ArtLayerKind::kHook, kArtLayerSetStatus, false},
    {"_ZN3art11ClassLinker14RegisterNativeEPNS_6ThreadEPNS_9ArtMethodEPKv", ArtLayerKind::kHook,
     kArtLayerRegisterNative, false},
    {"_ZN3art11ClassLinker16UnregisterNativeEPNS_6ThreadEPNS_9ArtMethodE", ArtLayerKind::kHook,
     kArtLayerUnregisterNative, false},
    {"_ZN3art11ClassLinker22FixupStaticTrampolinesEPNS_6ThreadENS_6ObjPtrINS_6mirror5ClassEEE",
     ArtLayerKind::kHook, kArtLayerFixupStaticTrampolines, false},
    {"_ZN3art3jit12JitCodeCache12DoCollectionEPNS_6ThreadE", ArtLayerKind::kHook,
     kArtLayerDoCollection, false},
    {"_ZN3art12ProfileSaver20ProcessProfilingInfoEbPt", ArtLayerKind::kHook,
     kArtLayerProcessProfilingInfo, false},
    // Called by frameworks.
    {"_ZN3artL15GetMethodShortyEP7_JNIEnvP10_jmethodID", ArtLayerKind::kCall,
     kArtLayerGetMethodShorty, true},
    {"_ZN3art6Thread14CurrentFromGdbEv", ArtLayerKind::kCall, kArtLayerCurrentFromGdb, false},
    {"_ZN3art6mirror5Class13GetDescriptorEPNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_"
     "9allocatorIcEEEE",
     ArtLayerKind::kCall, kArtLayerGetDescriptor, false},
    {"_ZN3art6mirror5Class11GetClassDefEv", ArtLayerKind::kCall, kArtLayerGetClassDef, false},
    {"_ZN3art7Runtime20SetRuntimeDebugStateENS0_17RuntimeDebugStateE", ArtLayerKind::kCall,
     kArtLayerSetRuntimeDebugState, false},
    {"_ZN3art16ScopedSuspendAllC2EPKcb", ArtLayerKind::kCall, kArtLayerSuspendAllBegin, false},
    {"_ZN3art16ScopedSuspendAllC1EPKcb", ArtLayerKind::kCall, kArtLayerSuspendAllBegin, false},
    {"_ZN3art16ScopedSuspendAllD2Ev", ArtLayerKind::kCall, kArtLayerSuspendAllEnd, false},
    {"_ZN3art16ScopedSuspendAllD1Ev", ArtLayerKind::kCall, kArtLayerSuspendAllEnd, false},
    {"_ZN3art2gc23ScopedGCCriticalSectionC2EPNS_6ThreadENS0_7GcCauseENS0_13CollectorTypeE",
     ArtLayerKind::kCall, kArtLayerGcCriticalSectionBegin, false},
    {"_ZN3art2gc23ScopedGCCriticalSectionC1EPNS_6ThreadENS0_7GcCauseENS0_13CollectorTypeE",
     ArtLayerKind::kCall, kArtLayerGcCriticalSectionBegin, false},
    {"_ZN3art2gc23ScopedGCCriticalSectionD2Ev", ArtLayerKind::kCall,
     kArtLayerGcCriticalSectionEnd, false},
    {"_ZN3art2gc23ScopedGCCriticalSectionD1Ev", ArtLayerKind::kCall,
     kArtLayerGcCriticalSectionEnd, false},
    {"_ZN3art3jit12JitCodeCache18MoveObsoleteMethodEPNS_9ArtMethodES3_", ArtLayerKind::kCall,
     kArtLayerMoveObsoleteMethod, false},
    {"_ZN3artL18DexFile_setTrustedEP7_JNIEnvP7_jclassP8_jobject", ArtLayerKind::kCall,
     kArtLayerDexFileSetTrusted, true},
    {"_ZN3art9ArtMethod12PrettyMethodEPS0_b", ArtLayerKind::kCall, kArtLayerPrettyMethod, false},
    // The packers' (ADR 0086), and data.
    {kArtLoadClassSymbol, ArtLayerKind::kLoadClass, -1, false},
    {"_ZN3art7Runtime9instance_E", ArtLayerKind::kInstance, -1, false},
    {"art_quick_to_interpreter_bridge", ArtLayerKind::kAddress, -1, true},
};
const size_t kArtLayerSymbolCount = std::size(kArtLayerSymbols);

std::string ArtLayerImportName(int function) {
  char name[32];
  std::snprintf(name, sizeof(name), "__gesher_art_layer_%02d", function);
  return name;
}

namespace {

// A function's code: a frame-pointer prologue undone at once and one-byte
// NOPs, 16 bytes of whole, position-independent instructions (a boundary at
// 1, 4 and every byte from 5) that an inline hook can displace, whether it
// writes a 5-byte relative jump, Dobby's 6-byte `jmp [rip+disp32]`, or a 12-
// or 14-byte absolute one; then a jump through the function's GOT slot
// (displacement patched in), and padding to 32 bytes. No multi-byte NOP
// (0F 1F /0): Dobby's x86 decoder takes 0F 19-0F 1F for two bytes without a
// ModRM, so it would relocate a part of one and its backup would run garbage.
constexpr uint8_t kLayerFunctionCode[32] = {
    0x55,                                // push rbp
    0x48, 0x89, 0xe5,                    // mov rbp, rsp
    0x5d,                                // pop rbp
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90,  // nop x11
    0x90, 0x90, 0x90, 0x90, 0x90,
    0xff, 0x25, 0x00, 0x00, 0x00, 0x00,  // jmp qword [rip+disp32]
    0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
};
constexpr size_t kLayerJumpDisplacement = 18;
constexpr size_t kLayerJumpEnd = 22;
static_assert(kArtLayerPrologue == 16);

// Functions start after the ELF and program headers, all in the image's first
// page: an inline hook's near data then goes 2 GiB below that page, which is
// 64-KiB aligned when the image is (ArtLayerBaseCandidates), and Windows can
// reserve it there.
constexpr size_t kLayerTextStart = 0x180;

// Section indices, in the order a section-header parser that takes the first
// SHT_PROGBITS after .dynsym and .dynstr as its bias (LSPosed's ElfImg) needs:
// .dynsym and .dynstr before .text.
enum LayerSection : uint16_t {
  kSecNull, kSecDynsym, kSecDynstr, kSecHash, kSecGnuHash, kSecRela, kSecText, kSecDynamic,
  kSecGot, kSecData, kSecSymtab, kSecStrtab, kSecShstrtab, kSecCount
};

}  // namespace

std::string ArtLayerImage(uint64_t base, uint64_t bridge, ArtLayerLayout* layout) {
  ArtLayerLayout l;
  constexpr int kPhnum = 5;
  std::vector<uint8_t> out(sizeof(Elf64_Ehdr) + kPhnum * sizeof(Elf64_Phdr), 0);
  static_assert(sizeof(Elf64_Ehdr) + kPhnum * sizeof(Elf64_Phdr) <= kLayerTextStart);
  out.resize(kLayerTextStart, 0);

  // .text: the functions in their order (hooks first), then LoadClass.
  for (int f = 0; f < kArtLayerFunctionCount; ++f) {
    l.function[f] = Append(&out, kLayerFunctionCode, sizeof(kLayerFunctionCode), 32);
  }
  l.load_class = Append(&out, kLoadClassCode, sizeof(kLoadClassCode), 32);
  const size_t text = l.function[0];
  const size_t text_size = out.size() - text;

  // Strings: "", soname, the imports, then every symbol's name.
  std::string strtab(1, '\0');
  auto add_string = [&strtab](const std::string& s) {
    const auto offset = static_cast<uint32_t>(strtab.size());
    strtab += s;
    strtab += '\0';
    return offset;
  };
  const uint32_t soname_name = add_string(kSoname);
  const bool has_bridge = bridge != 0;

  // .dynsym: null, an undefined import per function (its GOT slot's), then the
  // global symbols, which DT_GNU_HASH covers from index `first_export`.
  std::vector<Elf64_Sym> dynsyms(1);
  for (int f = 0; f < kArtLayerFunctionCount; ++f) {
    Elf64_Sym s = {};
    s.st_name = add_string(ArtLayerImportName(f));
    s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
    s.st_shndx = SHN_UNDEF;
    dynsyms.push_back(s);
  }
  const size_t first_export = dynsyms.size();
  // .symtab: null, the local symbols (sh_info is the first global), then the
  // globals as in .dynsym.
  std::vector<Elf64_Sym> locals;
  std::vector<size_t> instance_dyn, instance_sym;  // patched once .data is placed
  auto symbol = [&](const ArtLayerSymbol& d, uint32_t name) {
    Elf64_Sym s = {};
    s.st_name = name;
    const uint8_t bind = d.local ? STB_LOCAL : STB_GLOBAL;
    switch (d.kind) {
      case ArtLayerKind::kHook:
      case ArtLayerKind::kCall:
        s.st_info = ELF64_ST_INFO(bind, STT_FUNC);
        s.st_shndx = kSecText;
        s.st_value = l.function[d.function];
        s.st_size = sizeof(kLayerFunctionCode);
        break;
      case ArtLayerKind::kLoadClass:
        s.st_info = ELF64_ST_INFO(bind, STT_FUNC);
        s.st_shndx = kSecText;
        s.st_value = l.load_class;
        s.st_size = sizeof(kLoadClassCode);
        break;
      case ArtLayerKind::kInstance:
        s.st_info = ELF64_ST_INFO(bind, STT_OBJECT);
        s.st_shndx = kSecData;
        s.st_size = 8;
        break;
      case ArtLayerKind::kAddress:
        // ART's own code: a value that base + st_value turns into its address.
        s.st_info = ELF64_ST_INFO(bind, STT_FUNC);
        s.st_shndx = kSecText;
        s.st_value = bridge - base;
        s.st_size = sizeof(kLayerFunctionCode);
        break;
    }
    return s;
  };
  for (size_t i = 0; i < kArtLayerSymbolCount; ++i) {
    const ArtLayerSymbol& d = kArtLayerSymbols[i];
    if (d.kind == ArtLayerKind::kAddress && !has_bridge) continue;
    const Elf64_Sym s = symbol(d, add_string(d.name));
    if (d.local) {
      locals.push_back(s);
    } else {
      if (d.kind == ArtLayerKind::kInstance) instance_dyn.push_back(dynsyms.size());
      dynsyms.push_back(s);
    }
  }
  std::vector<Elf64_Sym> syms(1);
  syms.insert(syms.end(), locals.begin(), locals.end());
  const auto first_global = static_cast<uint32_t>(syms.size());
  for (size_t i = 1; i < dynsyms.size(); ++i) {
    if (std::find(instance_dyn.begin(), instance_dyn.end(), i) != instance_dyn.end()) {
      instance_sym.push_back(syms.size());
    }
    syms.push_back(dynsyms[i]);
  }
  const size_t ndyn = dynsyms.size();
  const size_t nsyms = syms.size();
  const size_t dynsym = Append(&out, dynsyms.data(), ndyn * sizeof(Elf64_Sym), 8);
  const size_t dynstr = Append(&out, strtab.data(), strtab.size(), 1);

  // DT_HASH: one bucket whose chain runs from the last symbol down to index 1.
  std::vector<uint32_t> hash = {1, static_cast<uint32_t>(ndyn), static_cast<uint32_t>(ndyn - 1)};
  for (size_t i = 0; i < ndyn; ++i) hash.push_back(i == 0 ? 0 : static_cast<uint32_t>(i - 1));
  const size_t sysv_hash = Append(&out, hash.data(), hash.size() * 4, 8);

  // DT_GNU_HASH: one bucket from the first export, a one-word bloom filter.
  constexpr uint32_t kBloomShift = 6;
  std::vector<uint8_t> gnu;
  {
    const uint32_t header[] = {1, static_cast<uint32_t>(first_export), 1, kBloomShift};
    uint64_t bloom = 0;
    std::vector<uint32_t> chain;
    for (size_t i = first_export; i < ndyn; ++i) {
      const uint32_t h = GnuHash(strtab.c_str() + dynsyms[i].st_name);
      bloom |= (uint64_t{1} << (h % 64)) | (uint64_t{1} << ((h >> kBloomShift) % 64));
      chain.push_back((h & ~1u) | (i + 1 == ndyn ? 1u : 0u));
    }
    const auto bucket = static_cast<uint32_t>(first_export);
    Append(&gnu, header, sizeof(header), 1);
    Append(&gnu, &bloom, sizeof(bloom), 1);
    Append(&gnu, &bucket, sizeof(bucket), 1);
    Append(&gnu, chain.data(), chain.size() * 4, 1);
  }
  const size_t gnu_hash = Append(&out, gnu.data(), gnu.size(), 8);

  // .rela.dyn: R_X86_64_GLOB_DAT for each function's GOT slot (filled below).
  const size_t nrela = kArtLayerFunctionCount;
  const size_t rela = Append(&out, std::vector<uint8_t>(nrela * sizeof(Elf64_Rela)).data(),
                             nrela * sizeof(Elf64_Rela), 8);
  constexpr size_t kDynCount = 12;
  const size_t dynamic = Append(&out, std::vector<uint8_t>(kDynCount * sizeof(Elf64_Dyn)).data(),
                                kDynCount * sizeof(Elf64_Dyn), 8);
  const size_t symtab = Append(&out, std::vector<uint8_t>(nsyms * sizeof(Elf64_Sym)).data(),
                               nsyms * sizeof(Elf64_Sym), 8);
  const size_t symstr = Append(&out, strtab.data(), strtab.size(), 1);
  const char shstr[] =
      "\0.dynsym\0.dynstr\0.hash\0.gnu.hash\0.rela.dyn\0.text\0.dynamic\0.got\0.data\0.symtab\0"
      ".strtab\0.shstrtab";
  const size_t shstrtab = Append(&out, shstr, sizeof(shstr), 1);
  const size_t shoff = Append(&out, std::vector<uint8_t>(kSecCount * sizeof(Elf64_Shdr)).data(),
                              kSecCount * sizeof(Elf64_Shdr), 8);
  // Whole pages for the read-execute segment (gesher-base names only whole
  // pages of a file in /proc/self/maps), then the GOT's page (made read-only
  // once bound, as RELRO is on a device) and the .data page.
  out.resize((out.size() + kPage - 1) / kPage * kPage, 0);
  l.text_end = out.size();
  l.got = out.size();
  const size_t data = l.got + kPage;
  l.instance = data;
  out.resize(data + kPage, 0);
  l.size = out.size();

  for (size_t i : instance_dyn) dynsyms[i].st_value = l.instance;
  for (size_t i : instance_sym) syms[i].st_value = l.instance;
  std::memcpy(out.data() + dynsym, dynsyms.data(), ndyn * sizeof(Elf64_Sym));
  std::memcpy(out.data() + symtab, syms.data(), nsyms * sizeof(Elf64_Sym));

  for (int f = 0; f < kArtLayerFunctionCount; ++f) {
    const size_t at = l.function[f];
    const size_t slot = l.got + 8 * f;
    Put(&out, at + kLayerJumpDisplacement,
        static_cast<int32_t>(static_cast<int64_t>(slot) - static_cast<int64_t>(at + kLayerJumpEnd)));
    Elf64_Rela r = {};
    r.r_offset = slot;
    r.r_info = ELF64_R_INFO(1 + f, R_X86_64_GLOB_DAT);
    Put(&out, rela + f * sizeof(Elf64_Rela), r);
  }
  const Elf64_Dyn dyn[kDynCount] = {
      {DT_HASH, {sysv_hash}},
      {DT_GNU_HASH, {gnu_hash}},
      {DT_STRTAB, {dynstr}},
      {DT_SYMTAB, {dynsym}},
      {DT_STRSZ, {strtab.size()}},
      {DT_SYMENT, {sizeof(Elf64_Sym)}},
      {DT_RELA, {rela}},
      {DT_RELASZ, {nrela * sizeof(Elf64_Rela)}},
      {DT_RELAENT, {sizeof(Elf64_Rela)}},
      {DT_SONAME, {soname_name}},
      {DT_FLAGS, {DF_BIND_NOW}},
      {DT_NULL, {0}},
  };
  std::memcpy(out.data() + dynamic, dyn, sizeof(dyn));

  auto name_of = [&](const char* section) {
    for (size_t i = 0; i < sizeof(shstr); ++i) {
      if (std::strcmp(shstr + i, section) == 0) return static_cast<uint32_t>(i);
    }
    return 0u;
  };
  auto section = [&](int i, const char* name, uint32_t type, uint64_t flags, size_t offset,
                     size_t size, uint32_t link, uint32_t info, uint64_t align, uint64_t entsize) {
    Elf64_Shdr sh = {};
    sh.sh_name = name_of(name);
    sh.sh_type = type;
    sh.sh_flags = flags;
    sh.sh_addr = (flags & SHF_ALLOC) != 0 ? offset : 0;
    sh.sh_offset = offset;
    sh.sh_size = size;
    sh.sh_link = link;
    sh.sh_info = info;
    sh.sh_addralign = align;
    sh.sh_entsize = entsize;
    Put(&out, shoff + i * sizeof(Elf64_Shdr), sh);
  };
  section(kSecDynsym, ".dynsym", SHT_DYNSYM, SHF_ALLOC, dynsym, ndyn * sizeof(Elf64_Sym),
          kSecDynstr, 1, 8, sizeof(Elf64_Sym));
  section(kSecDynstr, ".dynstr", SHT_STRTAB, SHF_ALLOC, dynstr, strtab.size(), 0, 0, 1, 0);
  section(kSecHash, ".hash", SHT_HASH, SHF_ALLOC, sysv_hash, hash.size() * 4, kSecDynsym, 0, 8, 4);
  section(kSecGnuHash, ".gnu.hash", SHT_GNU_HASH, SHF_ALLOC, gnu_hash, gnu.size(), kSecDynsym, 0,
          8, 0);
  section(kSecRela, ".rela.dyn", SHT_RELA, SHF_ALLOC, rela, nrela * sizeof(Elf64_Rela), kSecDynsym,
          0, 8, sizeof(Elf64_Rela));
  section(kSecText, ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, text, text_size, 0, 0, 32,
          0);
  section(kSecDynamic, ".dynamic", SHT_DYNAMIC, SHF_ALLOC, dynamic, sizeof(dyn), kSecDynstr, 0, 8,
          sizeof(Elf64_Dyn));
  section(kSecGot, ".got", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, l.got,
          kArtLayerFunctionCount * 8, 0, 0, 8, 8);
  section(kSecData, ".data", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, data, 8, 0, 0, 8, 0);
  section(kSecSymtab, ".symtab", SHT_SYMTAB, 0, symtab, nsyms * sizeof(Elf64_Sym), kSecStrtab,
          first_global, 8, sizeof(Elf64_Sym));
  section(kSecStrtab, ".strtab", SHT_STRTAB, 0, symstr, strtab.size(), 0, 0, 1, 0);
  section(kSecShstrtab, ".shstrtab", SHT_STRTAB, 0, shstrtab, sizeof(shstr), 0, 0, 1, 0);

  Elf64_Ehdr eh = {};
  std::memcpy(eh.e_ident, ELFMAG, SELFMAG);
  eh.e_ident[EI_CLASS] = ELFCLASS64;
  eh.e_ident[EI_DATA] = ELFDATA2LSB;
  eh.e_ident[EI_VERSION] = EV_CURRENT;
  eh.e_ident[EI_OSABI] = ELFOSABI_NONE;
  eh.e_type = ET_DYN;
  eh.e_machine = EM_X86_64;
  eh.e_version = EV_CURRENT;
  eh.e_phoff = sizeof(Elf64_Ehdr);
  eh.e_shoff = shoff;
  eh.e_ehsize = sizeof(Elf64_Ehdr);
  eh.e_phentsize = sizeof(Elf64_Phdr);
  eh.e_phnum = kPhnum;
  eh.e_shentsize = sizeof(Elf64_Shdr);
  eh.e_shnum = kSecCount;
  eh.e_shstrndx = kSecShstrtab;
  Put(&out, 0, eh);

  Elf64_Phdr ph[kPhnum] = {};
  ph[0].p_type = PT_LOAD;
  ph[0].p_flags = PF_R | PF_X;
  ph[0].p_filesz = ph[0].p_memsz = l.text_end;
  ph[0].p_align = kPage;
  ph[1].p_type = PT_LOAD;
  ph[1].p_flags = PF_R | PF_W;
  ph[1].p_offset = ph[1].p_vaddr = ph[1].p_paddr = l.got;
  ph[1].p_filesz = ph[1].p_memsz = 2 * kPage;
  ph[1].p_align = kPage;
  ph[2].p_type = PT_DYNAMIC;
  ph[2].p_flags = PF_R;
  ph[2].p_offset = ph[2].p_vaddr = ph[2].p_paddr = dynamic;
  ph[2].p_filesz = ph[2].p_memsz = sizeof(dyn);
  ph[2].p_align = 8;
  ph[3].p_type = PT_GNU_RELRO;
  ph[3].p_flags = PF_R;
  ph[3].p_offset = ph[3].p_vaddr = ph[3].p_paddr = l.got;
  ph[3].p_filesz = ph[3].p_memsz = kPage;
  ph[3].p_align = 1;
  ph[4].p_type = PT_GNU_STACK;
  ph[4].p_flags = PF_R | PF_W;
  for (int i = 0; i < kPhnum; ++i) Put(&out, sizeof(Elf64_Ehdr) + i * sizeof(Elf64_Phdr), ph[i]);
  if (layout != nullptr) *layout = l;
  return std::string(out.begin(), out.end());
}

std::vector<uint64_t> ArtLayerBaseCandidates(uint64_t bridge) {
  constexpr uint64_t kGranule = 0x10000;
  constexpr uint64_t kGiB = uint64_t{1} << 30;
  constexpr uint64_t kDistance = 64 * kGiB;    // from the bridge (dalvikvm.exe)
  constexpr uint64_t kLowest = 16 * kGiB;      // above ART's low-4-GiB heap
  constexpr uint64_t kHighest = 0x7ff000000000ull;
  const uint64_t anchor = bridge != 0 ? bridge / kGranule * kGranule : 0x7ff600000000ull;
  std::vector<uint64_t> out;
  for (int i = 0; i < 16; ++i) {
    const uint64_t step = kDistance + static_cast<uint64_t>(i) * 4 * kGiB;
    if (anchor > step && anchor - step >= kLowest) out.push_back(anchor - step);
    if (anchor + step < kHighest) out.push_back(anchor + step);
  }
  return out;
}

// The layer and the arm64 stand-ins are loaded once, under these (in the fork
// set, ADR 0092).
std::mutex g_art_shim_mutex;
std::mutex g_art_shim_arm64_mutex;

namespace {

ArtLayer g_layer;
std::atomic<const ArtLayer*> g_loaded_layer{nullptr};
// Why the loaded object failed its checks (then for good), under g_art_shim_mutex.
std::string g_layer_failure;
// The targets LoadArtLayer is binding on this thread, while it loads.
thread_local const ArtLayerTargets* t_layer_targets = nullptr;

void* ResolveArtLayerImport(const char* name) {
  const ArtLayerTargets* targets = t_layer_targets;
  constexpr std::string_view kPrefix = "__gesher_art_layer_";
  if (targets == nullptr || std::strncmp(name, kPrefix.data(), kPrefix.size()) != 0) return nullptr;
  const char* digits = name + kPrefix.size();
  if (digits[0] < '0' || digits[0] > '9' || digits[1] < '0' || digits[1] > '9' || digits[2] != 0) {
    return nullptr;
  }
  const int f = (digits[0] - '0') * 10 + (digits[1] - '0');
  return f < kArtLayerFunctionCount ? targets->functions[f] : nullptr;
}

}  // namespace

const ArtLayer* LoadedArtLayer() { return g_loaded_layer.load(std::memory_order_acquire); }

const ArtLayer* LoadArtLayer(const std::string& dir, const ArtLayerTargets& targets,
                             std::string* error, void (*watch)()) {
  std::lock_guard<std::mutex> lock(g_art_shim_mutex);
  if (const ArtLayer* loaded = g_loaded_layer.load(std::memory_order_acquire)) return loaded;
  if (!g_layer_failure.empty()) {
    *error = g_layer_failure;
    return nullptr;
  }
  for (int f = 0; f < kArtLayerFunctionCount; ++f) {
    if (targets.functions[f] == nullptr) {
      *error = "no host function for " + ArtLayerImportName(f);
      return nullptr;
    }
  }
  ArtLayerLayout layout;
  ArtLayerImage(0, targets.bridge, &layout);
  // Its load address first: the image depends on it (the bridge's st_value).
  void* reservation = nullptr;
  for (uint64_t at : ArtLayerBaseCandidates(targets.bridge)) {
    void* p = mmap(reinterpret_cast<void*>(at), layout.size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == reinterpret_cast<void*>(at)) {
      reservation = p;
      break;
    }
    if (p != MAP_FAILED) munmap(p, layout.size);
  }
  if (reservation == nullptr) {
    *error = "no free load address for libart.so";
    return nullptr;
  }
  const auto base = reinterpret_cast<uint64_t>(reservation);
  const std::string image = ArtLayerImage(base, targets.bridge, &layout);
  const std::string name = ImageDirectory(kArtShimKindX86_64, image);
  const std::string sub = dir + "/" + name;
  MakeDirectories(sub);
  MarkDirectoryUsed(sub);
  const std::string path = sub + "/" + kSoname;
  if (!WriteOnce(path, image, error)) {
    munmap(reservation, layout.size);
    return nullptr;
  }
  elf::LoadOptions options;
  options.use_reserved = true;
  options.reserved_addr = reservation;
  options.reserved_size = layout.size;
  options.stub_unresolved_functions = false;
  struct Binding {
    explicit Binding(const ArtLayerTargets* targets) { t_layer_targets = targets; }
    ~Binding() { t_layer_targets = nullptr; }
  } binding(&targets);
  // A failed load leaves the reservation PROT_NONE (elf::LoadOptions); give it back.
  elf::Library* lib = elf::Load(path.c_str(), error, options);
  if (lib == nullptr) {
    munmap(reservation, layout.size);
    return nullptr;
  }
  // From here the object is loaded and cannot be unloaded (the ELF loader
  // never unmaps): a check that fails now fails for the rest of the process,
  // rather than a retry mapping a second libart.so.
  auto fail = [&](const std::string& message) -> const ArtLayer* {
    g_layer_failure = message;
    *error = message;
    return nullptr;
  };
  // The file lives in a directory every app shares: what was mapped must be
  // the image this process built (another process could have replaced the
  // file between WriteOnce's comparison and the mapping).
  if (std::memcmp(reinterpret_cast<const void*>(base), image.data(), layout.text_end) != 0) {
    return fail(path + " changed after it was written: not this process's image");
  }
  ArtLayer& layer = g_layer;
  layer.base = base;
  layer.path = path;
  for (int f = 0; f < kArtLayerFunctionCount; ++f) {
    layer.functions[f] = reinterpret_cast<void*>(base + layout.function[f]);
    // The first bytes as the image has them (not as read back from memory).
    std::memcpy(layer.pristine[f], image.data() + layout.function[f], kArtLayerPrologue);
  }
  layer.load_class = reinterpret_cast<void*>(base + layout.load_class);
  layer.instance = reinterpret_cast<void*>(base + layout.instance);
  layer.text_begin = base;
  layer.text_end = base + layout.text_end;
  // The exports must be where the image says (the ELF loader looks them up as
  // any other object's).
  if (elf::Lookup(lib, kArtLoadClassSymbol) != layer.load_class ||
      elf::Lookup(lib, kArtLayerSymbols[0].name) != layer.functions[0]) {
    return fail(path + " did not load at its reserved address");
  }
  for (int f = 0; f < kArtLayerFunctionCount; ++f) {
    void* bound = nullptr;
    std::memcpy(&bound, reinterpret_cast<const void*>(base + layout.got + 8 * f), sizeof(bound));
    if (bound != targets.functions[f]) return fail(path + "'s GOT is not bound to the layer");
  }
  std::memcpy(layer.instance, &targets.runtime, sizeof(targets.runtime));
  // The GOT is bound: read-only from now on, as RELRO makes it on a device.
  if (mprotect(reinterpret_cast<void*>(base + layout.got), kPage, PROT_READ) != 0) {
    return fail("cannot make libart.so's GOT read-only: " + std::string(std::strerror(errno)));
  }
  // Writes to its code are watched before anyone can find the layer here, so
  // no inline hook can precede the watch (ART's hooks arm on it).
  if (watch != nullptr) elf::WatchCodeWrites(layer.text_begin, layer.text_end, watch);
  g_loaded_layer.store(&layer, std::memory_order_release);
  PruneArtShimDirectories(dir, name, kArtShimPruneAge);
  return &layer;
}

// --- the arm64 stand-in -------------------------------------------------------

const char kArtDisableVerifierSymbol[] = "_ZN3art7Runtime15DisableVerifierEv";
const char kArtIsVerificationEnabledSymbol[] = "_ZNK3art7Runtime21IsVerificationEnabledEv";
const char kArtIsVerificationSoftFailSymbol[] = "_ZNK3art7Runtime22IsVerificationSoftFailEv";
const char kArtOatVersionSymbol[] = "_ZN3art9OatHeader11kOatVersionE";
const char kArtRuntimeInstanceSymbol[] = "_ZN3art7Runtime9instance_E";
const char kArtOpenCommonSymbol[] =
    "_ZN3art13DexFileLoader10OpenCommonENSt3__110shared_ptrINS_16DexFileContainerEEEPKhmRKNS1_"
    "12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEENS1_8optionalIjEEPKNS_10OatDexFileE"
    "bbPSC_PNS_22DexFileLoaderErrorCodeE";
const char kArtOpenCommonEntrySymbol[] = "__gesher_art_open_common_entry";

const char kArtShimDisableVerifierImport[] = "__gesher_art_runtime_disable_verifier";
const char kArtShimIsVerificationEnabledImport[] = "__gesher_art_runtime_is_verification_enabled";
const char kArtShimIsVerificationSoftFailImport[] = "__gesher_art_runtime_is_verification_soft_fail";
const char kArtShimOpenCommonImport[] = "__gesher_art_dex_file_loader_open_common";

namespace {

constexpr uint32_t kA64Nop = 0xd503201f;

// LoadClass: a frame record around four NOPs. An inline hook replaces the first
// four or five instructions with a branch (LDR X17, #8; BR X17; .quad target)
// and runs the displaced ones from a trampoline; none is PC-relative.
constexpr uint32_t kA64LoadClass[] = {
    0xa9bf7bfd,                          // stp x29, x30, [sp, #-16]!
    0x910003fd,                          // mov x29, sp
    kA64Nop, kA64Nop, kA64Nop, kA64Nop,  // nop x4
    0xa8c17bfd,                          // ldp x29, x30, [sp], #16
    0xd65f03c0,                          // ret
};

// A Runtime member function: six NOPs a hook can displace, then a tail call
// through the function's GOT slot (LDR X16, <slot>; BR X16) to the host
// function the ELF loader bound it to. Its arguments and X30 are untouched.

uint32_t A64LdrLiteralX16(int64_t delta) {
  return 0x58000010u | ((static_cast<uint32_t>(delta / 4) & 0x7ffffu) << 5);
}

uint32_t A64Bl(int64_t delta) { return 0x94000000u | (static_cast<uint32_t>(delta / 4) & 0x3ffffffu); }

// DexFileLoader::OpenCommon (AAPCS64: the unique_ptr result's storage in X8,
// eight arguments in X0-X7, error_msg and error_code on the stack): six NOPs a
// hook can displace, then a call to the host function through the GOT with
// the storage first (X0) and the rest shifted up one, the ninth argument on
// as a stack argument, as the translator's host call passes them on.
constexpr uint32_t kA64OpenCommon[] = {
    kA64Nop, kA64Nop, kA64Nop, kA64Nop, kA64Nop, kA64Nop,
    0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
    0x910003fd,  // mov x29, sp
    0xd10083ff,  // sub sp, sp, #32
    0xa9412ba9,  // ldp x9, x10, [x29, #16]   ; error_msg, error_code
    0xf90003e7,  // str x7, [sp]              ; verify_checksum
    0xa900abe9,  // stp x9, x10, [sp, #8]
    0xaa0603e7,  // mov x7, x6
    0xaa0503e6,  // mov x6, x5
    0xaa0403e5,  // mov x5, x4
    0xaa0303e4,  // mov x4, x3
    0xaa0203e3,  // mov x3, x2
    0xaa0103e2,  // mov x2, x1
    0xaa0003e1,  // mov x1, x0
    0xaa0803e0,  // mov x0, x8
    0,           // ldr x16, <GOT slot>
    0xd63f0200,  // blr x16
    0x910003bf,  // mov sp, x29
    0xa8c17bfd,  // ldp x29, x30, [sp], #16
    0xd65f03c0,  // ret
};
constexpr size_t kA64OpenCommonLdr = 20;

// The entry ART calls (through a host entry, System V order): the storage
// first, then OpenCommon's arguments. It makes the device's call to
// OpenCommon, so a hook placed there runs as on a device.
constexpr uint32_t kA64OpenCommonEntry[] = {
    0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
    0x910003fd,  // mov x29, sp
    0xd10043ff,  // sub sp, sp, #16
    0xa941aba9,  // ldp x9, x10, [x29, #24]   ; error_msg, error_code
    0xa9002be9,  // stp x9, x10, [sp]
    0xaa0003e8,  // mov x8, x0
    0xaa0103e0,  // mov x0, x1
    0xaa0203e1,  // mov x1, x2
    0xaa0303e2,  // mov x2, x3
    0xaa0403e3,  // mov x3, x4
    0xaa0503e4,  // mov x4, x5
    0xaa0603e5,  // mov x5, x6
    0xaa0703e6,  // mov x6, x7
    0xf9400ba7,  // ldr x7, [x29, #16]        ; verify_checksum
    0,           // bl OpenCommon
    0x910003bf,  // mov sp, x29
    0xa8c17bfd,  // ldp x29, x30, [sp], #16
    0xd65f03c0,  // ret
};
constexpr size_t kA64OpenCommonEntryBl = 14;

}  // namespace

namespace {

// One arm64 stand-in object. A device's ART is two libraries: libart.so
// (ClassLinker, Runtime, OatHeader) and libdexfile.so (DexFileLoader, which
// libart.so imports); a shell looks for each symbol in the library that
// defines it there, so each stand-in exports what its library does.
std::string A64ShimImage(bool dexfile, const std::string& oat_version) {
  struct Function {
    const char* name;
    std::vector<uint32_t> words;
    int ldr = -1;   // the word loading a GOT slot
    int slot = -1;  // which
    int bl = -1;    // the word calling another function
    int callee = -1;
  };
  const std::vector<uint32_t> forwarder = {kA64Nop, kA64Nop, kA64Nop, kA64Nop,
                                           kA64Nop, kA64Nop, 0,       0xd61f0200 /* br x16 */};
  // libart.so: LoadClass, the three Runtime functions (each forwarding through
  // the import of the same index), then OatHeader::kOatVersion and
  // Runtime::instance_. libdexfile.so: OpenCommon (through its one import) and
  // its entry.
  const std::vector<const char*> imports =
      dexfile ? std::vector<const char*>{kArtShimOpenCommonImport}
              : std::vector<const char*>{kArtShimDisableVerifierImport,
                                         kArtShimIsVerificationEnabledImport,
                                         kArtShimIsVerificationSoftFailImport};
  const std::vector<Function> functions =
      dexfile ? std::vector<Function>{{kArtOpenCommonSymbol,
                                       {std::begin(kA64OpenCommon), std::end(kA64OpenCommon)},
                                       static_cast<int>(kA64OpenCommonLdr),
                                       0},
                                      {kArtOpenCommonEntrySymbol,
                                       {std::begin(kA64OpenCommonEntry), std::end(kA64OpenCommonEntry)},
                                       -1,
                                       -1,
                                       static_cast<int>(kA64OpenCommonEntryBl),
                                       0}}
              : std::vector<Function>{
                    {kArtLoadClassSymbol, {std::begin(kA64LoadClass), std::end(kA64LoadClass)}},
                    {kArtDisableVerifierSymbol, forwarder, 6, 0},
                    {kArtIsVerificationEnabledSymbol, forwarder, 6, 1},
                    {kArtIsVerificationSoftFailSymbol, forwarder, 6, 2}};
  const size_t kImports = imports.size();
  const size_t kFunctions = functions.size();
  const size_t objects = dexfile ? 0 : 2;  // kOatVersion, instance_
  const char* soname = dexfile ? kDexFileSoname : kSoname;
  constexpr int kPhnum = 4;
  constexpr int kShnum = 14;

  std::vector<uint8_t> out(sizeof(Elf64_Ehdr) + kPhnum * sizeof(Elf64_Phdr), 0);
  // .text: each function 32 bytes; the forwarders' LDR literals are patched
  // once the GOT's address is known.
  std::vector<size_t> fn_offset(kFunctions);
  for (size_t i = 0; i < kFunctions; ++i) {
    fn_offset[i] = Append(&out, functions[i].words.data(), functions[i].words.size() * 4,
                          i == 0 ? 64 : 16);
  }
  const size_t text = fn_offset[0];
  for (size_t i = 0; i < kFunctions; ++i) {
    if (functions[i].bl < 0) continue;
    const size_t at = fn_offset[i] + functions[i].bl * 4;
    Put(&out, at,
        A64Bl(static_cast<int64_t>(fn_offset[functions[i].callee]) - static_cast<int64_t>(at)));
  }
  const size_t text_size = out.size() - text;
  std::string version = oat_version;
  version.resize(4, '\0');
  const size_t rodata = Append(&out, version.data(), 4, 8);

  // Strings: "", soname, imports, exports.
  std::string strtab(1, '\0');
  auto add_string = [&strtab](const char* s) {
    const auto offset = static_cast<uint32_t>(strtab.size());
    strtab += s;
    strtab += '\0';
    return offset;
  };
  const uint32_t soname_name = add_string(soname);
  // Symbols: null, the imports (undefined), then the exports, which DT_GNU_HASH
  // covers from index symoffset on.
  std::vector<Elf64_Sym> syms(1 + kImports + kFunctions + objects);
  for (size_t i = 0; i < kImports; ++i) {
    Elf64_Sym& s = syms[1 + i];
    s.st_name = add_string(imports[i]);
    s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
    s.st_shndx = SHN_UNDEF;
  }
  const size_t first_export = 1 + kImports;
  for (size_t i = 0; i < kFunctions; ++i) {
    Elf64_Sym& s = syms[first_export + i];
    s.st_name = add_string(functions[i].name);
    s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
    s.st_shndx = 1;  // .text
    s.st_value = fn_offset[i];
    s.st_size = functions[i].words.size() * 4;
  }
  // Runtime::instance_ (its value set after loading, LoadArtShimArm64) lives
  // in .data, after the GOT in the read-write page; its address below.
  const size_t instance_index = syms.size() - 1;
  if (!dexfile) {
    Elf64_Sym& s = syms[syms.size() - 2];
    s.st_name = add_string(kArtOatVersionSymbol);
    s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_OBJECT);
    s.st_shndx = 2;  // .rodata
    s.st_value = rodata;
    s.st_size = 4;
    syms[instance_index].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_OBJECT);
    syms[instance_index].st_shndx = 13;  // .data
    syms[instance_index].st_size = 8;
    syms[instance_index].st_name = add_string(kArtRuntimeInstanceSymbol);
  }
  const size_t nsyms = syms.size();
  const size_t dynsym = Append(&out, syms.data(), nsyms * sizeof(Elf64_Sym), 8);
  const size_t dynstr = Append(&out, strtab.data(), strtab.size(), 1);

  // DT_HASH: one bucket whose chain runs from the last symbol down to index 1.
  std::vector<uint32_t> hash = {1, static_cast<uint32_t>(nsyms), static_cast<uint32_t>(nsyms - 1)};
  for (size_t i = 0; i < nsyms; ++i) hash.push_back(i == 0 ? 0 : static_cast<uint32_t>(i - 1));
  const size_t sysv_hash = Append(&out, hash.data(), hash.size() * 4, 8);

  // DT_GNU_HASH: one bucket from the first export, a one-word bloom filter.
  constexpr uint32_t kBloomShift = 6;
  std::vector<uint8_t> gnu;
  {
    const uint32_t header[] = {1, static_cast<uint32_t>(first_export), 1, kBloomShift};
    uint64_t bloom = 0;
    std::vector<uint32_t> chain;
    for (size_t i = first_export; i < nsyms; ++i) {
      const uint32_t h = GnuHash(strtab.c_str() + syms[i].st_name);
      bloom |= (uint64_t{1} << (h % 64)) | (uint64_t{1} << ((h >> kBloomShift) % 64));
      chain.push_back((h & ~1u) | (i + 1 == nsyms ? 1u : 0u));
    }
    const uint32_t bucket = static_cast<uint32_t>(first_export);
    Append(&gnu, header, sizeof(header), 1);
    Append(&gnu, &bloom, sizeof(bloom), 1);
    Append(&gnu, &bucket, sizeof(bucket), 1);
    Append(&gnu, chain.data(), chain.size() * 4, 1);
  }
  const size_t gnu_hash = Append(&out, gnu.data(), gnu.size(), 8);

  // .rela.dyn: R_AARCH64_GLOB_DAT for each GOT slot; the GOT is the first
  // bytes of the read-write segment, whose address is known only below.
  const size_t rela = Append(&out, std::vector<uint8_t>(kImports * sizeof(Elf64_Rela)).data(),
                             kImports * sizeof(Elf64_Rela), 8);
  const size_t dyn_count = 12;
  const size_t dynamic = Append(&out, std::vector<uint8_t>(dyn_count * sizeof(Elf64_Dyn)).data(),
                                dyn_count * sizeof(Elf64_Dyn), 8);
  const size_t symtab = Append(&out, syms.data(), nsyms * sizeof(Elf64_Sym), 8);
  const size_t symstr = Append(&out, strtab.data(), strtab.size(), 1);
  const char shstr[] =
      "\0.text\0.rodata\0.dynsym\0.dynstr\0.hash\0.gnu.hash\0.rela.dyn\0.dynamic\0.symtab\0"
      ".strtab\0.shstrtab\0.got\0.data";
  const size_t shstrtab = Append(&out, shstr, sizeof(shstr), 1);
  const size_t shoff = Append(&out, std::vector<uint8_t>(kShnum * sizeof(Elf64_Shdr)).data(),
                              kShnum * sizeof(Elf64_Shdr), 8);
  // Whole pages for the read-execute segment (see ArtShimImage), then one
  // read-write page holding the GOT.
  out.resize((out.size() + kPage - 1) / kPage * kPage, 0);
  const size_t rx_size = out.size();
  const size_t got = rx_size;
  const size_t data = got + 64;
  out.resize(rx_size + kPage, 0);
  if (!dexfile) {
    syms[instance_index].st_value = data;
    const size_t entry = instance_index * sizeof(Elf64_Sym);
    std::memcpy(&out[dynsym + entry], &syms[instance_index], sizeof(Elf64_Sym));
    std::memcpy(&out[symtab + entry], &syms[instance_index], sizeof(Elf64_Sym));
  }

  for (size_t i = 0; i < kFunctions; ++i) {
    if (functions[i].ldr < 0) continue;
    const size_t ldr = fn_offset[i] + functions[i].ldr * 4;
    const size_t slot = got + functions[i].slot * 8;
    Put(&out, ldr, A64LdrLiteralX16(static_cast<int64_t>(slot) - static_cast<int64_t>(ldr)));
  }
  for (size_t i = 0; i < kImports; ++i) {
    Elf64_Rela r = {};
    r.r_offset = got + i * 8;
    r.r_info = ELF64_R_INFO(1 + i, R_AARCH64_GLOB_DAT);
    Put(&out, rela + i * sizeof(Elf64_Rela), r);
  }
  const Elf64_Dyn dyn[dyn_count] = {
      {DT_HASH, {sysv_hash}},
      {DT_GNU_HASH, {gnu_hash}},
      {DT_STRTAB, {dynstr}},
      {DT_SYMTAB, {dynsym}},
      {DT_STRSZ, {strtab.size()}},
      {DT_SYMENT, {sizeof(Elf64_Sym)}},
      {DT_RELA, {rela}},
      {DT_RELASZ, {kImports * sizeof(Elf64_Rela)}},
      {DT_RELAENT, {sizeof(Elf64_Rela)}},
      {DT_SONAME, {soname_name}},
      {DT_FLAGS, {DF_BIND_NOW}},
      {DT_NULL, {0}},
  };
  std::memcpy(out.data() + dynamic, dyn, sizeof(dyn));

  auto name_of = [&](const char* section) {
    for (size_t i = 0; i < sizeof(shstr); ++i) {
      if (std::strcmp(shstr + i, section) == 0) return static_cast<uint32_t>(i);
    }
    return 0u;
  };
  auto section = [&](int i, const char* name, uint32_t type, uint64_t flags, size_t offset,
                     size_t size, uint32_t link, uint32_t info, uint64_t align, uint64_t entsize) {
    Elf64_Shdr sh = {};
    sh.sh_name = name_of(name);
    sh.sh_type = type;
    sh.sh_flags = flags;
    sh.sh_addr = (flags & SHF_ALLOC) != 0 ? offset : 0;
    sh.sh_offset = offset;
    sh.sh_size = size;
    sh.sh_link = link;
    sh.sh_info = info;
    sh.sh_addralign = align;
    sh.sh_entsize = entsize;
    Put(&out, shoff + i * sizeof(Elf64_Shdr), sh);
  };
  const auto first_global = static_cast<uint32_t>(1);
  section(1, ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, text, text_size, 0, 0, 64, 0);
  section(2, ".rodata", SHT_PROGBITS, SHF_ALLOC, rodata, 4, 0, 0, 8, 0);
  section(3, ".dynsym", SHT_DYNSYM, SHF_ALLOC, dynsym, nsyms * sizeof(Elf64_Sym), 4, first_global, 8,
          sizeof(Elf64_Sym));
  section(4, ".dynstr", SHT_STRTAB, SHF_ALLOC, dynstr, strtab.size(), 0, 0, 1, 0);
  section(5, ".hash", SHT_HASH, SHF_ALLOC, sysv_hash, hash.size() * 4, 3, 0, 8, 4);
  section(6, ".gnu.hash", SHT_GNU_HASH, SHF_ALLOC, gnu_hash, gnu.size(), 3, 0, 8, 0);
  section(7, ".rela.dyn", SHT_RELA, SHF_ALLOC, rela, kImports * sizeof(Elf64_Rela), 3, 0, 8,
          sizeof(Elf64_Rela));
  section(8, ".dynamic", SHT_DYNAMIC, SHF_ALLOC, dynamic, sizeof(dyn), 4, 0, 8, sizeof(Elf64_Dyn));
  section(9, ".symtab", SHT_SYMTAB, 0, symtab, nsyms * sizeof(Elf64_Sym), 10, first_global, 8,
          sizeof(Elf64_Sym));
  section(10, ".strtab", SHT_STRTAB, 0, symstr, strtab.size(), 0, 0, 1, 0);
  section(11, ".shstrtab", SHT_STRTAB, 0, shstrtab, sizeof(shstr), 0, 0, 1, 0);
  section(12, ".got", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, got, kImports * 8, 0, 0, 8, 8);
  section(13, ".data", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, data, 8, 0, 0, 8, 0);

  Elf64_Ehdr eh = {};
  std::memcpy(eh.e_ident, ELFMAG, SELFMAG);
  eh.e_ident[EI_CLASS] = ELFCLASS64;
  eh.e_ident[EI_DATA] = ELFDATA2LSB;
  eh.e_ident[EI_VERSION] = EV_CURRENT;
  eh.e_ident[EI_OSABI] = ELFOSABI_NONE;
  eh.e_type = ET_DYN;
  eh.e_machine = EM_AARCH64;
  eh.e_version = EV_CURRENT;
  eh.e_phoff = sizeof(Elf64_Ehdr);
  eh.e_shoff = shoff;
  eh.e_ehsize = sizeof(Elf64_Ehdr);
  eh.e_phentsize = sizeof(Elf64_Phdr);
  eh.e_phnum = kPhnum;
  eh.e_shentsize = sizeof(Elf64_Shdr);
  eh.e_shnum = kShnum;
  eh.e_shstrndx = 11;
  Put(&out, 0, eh);

  Elf64_Phdr ph[kPhnum] = {};
  ph[0].p_type = PT_LOAD;
  ph[0].p_flags = PF_R | PF_X;
  ph[0].p_filesz = ph[0].p_memsz = rx_size;
  ph[0].p_align = kPage;
  ph[1].p_type = PT_LOAD;
  ph[1].p_flags = PF_R | PF_W;
  ph[1].p_offset = ph[1].p_vaddr = ph[1].p_paddr = got;
  ph[1].p_filesz = ph[1].p_memsz = kPage;
  ph[1].p_align = kPage;
  ph[2].p_type = PT_DYNAMIC;
  ph[2].p_flags = PF_R;
  ph[2].p_offset = ph[2].p_vaddr = ph[2].p_paddr = dynamic;
  ph[2].p_filesz = ph[2].p_memsz = sizeof(dyn);
  ph[2].p_align = 8;
  ph[3].p_type = PT_GNU_STACK;
  ph[3].p_flags = PF_R | PF_W;
  for (int i = 0; i < kPhnum; ++i) Put(&out, sizeof(Elf64_Ehdr) + i * sizeof(Elf64_Phdr), ph[i]);
  return std::string(out.begin(), out.end());
}

}  // namespace

std::string ArtShimImageArm64(const std::string& oat_version) {
  return A64ShimImage(false, oat_version);
}

std::string DexFileShimImageArm64() { return A64ShimImage(true, std::string()); }

namespace {

// The imports LoadArtShimArm64 is binding on this thread, while it loads.
thread_local const ArtShimArm64Imports* t_loading_imports = nullptr;

}  // namespace

void* ResolveArtShimImport(const char* name) {
  if (name == nullptr) return nullptr;
  if (void* layer = ResolveArtLayerImport(name)) return layer;
  const ArtShimArm64Imports* imports = t_loading_imports;
  if (imports == nullptr) return nullptr;
  if (std::strcmp(name, kArtShimDisableVerifierImport) == 0) return imports->disable_verifier;
  if (std::strcmp(name, kArtShimIsVerificationEnabledImport) == 0) {
    return imports->is_verification_enabled;
  }
  if (std::strcmp(name, kArtShimIsVerificationSoftFailImport) == 0) {
    return imports->is_verification_soft_fail;
  }
  if (std::strcmp(name, kArtShimOpenCommonImport) == 0) return imports->open_common;
  return nullptr;
}

void* LoadArtShimArm64(const std::string& dir, const std::string& oat_version, void* runtime,
                       const ArtShimArm64Imports& imports, void** open_common_entry,
                       std::string* path, std::string* error) {
  static void* entry = nullptr;
  static void* open_common = nullptr;
  static std::string loaded_path;
  std::lock_guard<std::mutex> lock(g_art_shim_arm64_mutex);
  if (entry != nullptr) {
    *path = loaded_path;
    *open_common_entry = open_common;
    return entry;
  }
  // Both objects in one directory named after their contents, as a device's
  // are in its ART module's lib64.
  const std::string image = ArtShimImageArm64(oat_version);
  const std::string dexfile_image = DexFileShimImageArm64();
  const std::string name = ImageDirectory(kArtShimKindArm64, image, dexfile_image);
  const std::string sub = dir + "/" + name;
  MakeDirectories(sub);
  MarkDirectoryUsed(sub);
  const std::string dexfile_path = sub + "/" + kDexFileSoname;
  *path = sub + "/" + kSoname;
  // Their imports resolve, on this thread and during these loads only, to
  // `imports` (ResolveArtShimImport).
  struct Binding {
    explicit Binding(const ArtShimArm64Imports* imports) { t_loading_imports = imports; }
    ~Binding() { t_loading_imports = nullptr; }
  } binding(&imports);
  // An object that loaded before a later step failed stays mapped (and named
  // in /proc/self/maps); the next call's elf::Load returns it by its soname
  // rather than loading it again.
  elf::Library* dexfile = nullptr;
  elf::Library* lib = nullptr;
  auto fail = [&](const std::string& message) -> void* {
    *error = message;
    if (dexfile != nullptr || lib != nullptr) {
      std::fprintf(stderr, "gesher art: arm64 stand-in incomplete (%s%s%s): %s\n",
                   dexfile != nullptr ? "libdexfile.so loaded" : "",
                   dexfile != nullptr && lib != nullptr ? ", " : "",
                   lib != nullptr ? "libart.so loaded" : "", message.c_str());
    }
    return nullptr;
  };
  if (!WriteOnce(dexfile_path, dexfile_image, error)) return fail(*error);
  dexfile = elf::Load(dexfile_path.c_str(), error);
  if (dexfile == nullptr) return fail(*error);
  if (!WriteOnce(*path, image, error)) return fail(*error);
  lib = elf::Load(path->c_str(), error);
  if (lib == nullptr) return fail(*error);
  if (!elf::IsAarch64(lib) || !elf::IsAarch64(dexfile)) {
    return fail(sub + " did not load as arm64 code");
  }
  void* fn = elf::Lookup(lib, kArtLoadClassSymbol);
  void* instance = elf::Lookup(lib, kArtRuntimeInstanceSymbol);
  void* open_common_fn = elf::Lookup(dexfile, kArtOpenCommonEntrySymbol);
  if (fn == nullptr || instance == nullptr || open_common_fn == nullptr) {
    return fail(*path + " lacks " +
                (fn == nullptr          ? kArtLoadClassSymbol
                 : instance == nullptr ? kArtRuntimeInstanceSymbol
                                       : kArtOpenCommonEntrySymbol));
  }
  std::memcpy(instance, &runtime, sizeof(runtime));
  entry = fn;
  open_common = open_common_fn;
  *open_common_entry = open_common;
  loaded_path = *path;
  PruneArtShimDirectories(dir, name, kArtShimPruneAge);
  return entry;
}

}  // namespace gesher::bionic

// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif
#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): loading the ART stand-ins in a forked child.
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::bionic::g_art_shim_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::bionic::g_art_shim_arm64_mutex);
#endif
