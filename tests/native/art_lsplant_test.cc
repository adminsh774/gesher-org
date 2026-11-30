// gesher: what an ART-hooking framework (LSPlant, as LSPatch and LSPosed use
// it, with Dobby as its inline hooker) does with libart.so, against Gesher's
// stand-in (ADR 0098), built with the NDK as C++ with its own libc++. Our own
// code: no framework's code is compiled in.
//
//   gesher_lsplant_find()  finds libart.so as LSPosed's ElfImg does: the first
//     "r--p" line followed by "r-xp", else the first "r-xp", else the first
//     "r--p" among the /proc/self/maps lines naming it (sscanf
//     "%llx-%*x %4s %*x %*s %*d %255s"); opens that path, reads its section
//     headers taking .dynsym, .dynstr and the bias as ElfImg does (the bias is
//     sh_addr - sh_offset of the first SHT_PROGBITS after .dynsym and .dynstr),
//     and resolves names through DT_GNU_HASH, then DT_HASH, then .symtab
//     (FUNC/OBJECT with a size), as base + st_value - bias.
//   gesher_lsplant_symbol(name) is that resolution.
//   gesher_lsplant_call_all() calls every function a framework calls, each with
//     its own value in every argument, std::string arguments and results in
//     this library's libc++; the host test checks what ART's side received.
//   gesher_lsplant_hook(name) hooks a function as Dobby does on x86-64: a
//     6-byte `jmp [rip+disp32]` over its first whole instructions, the 8-byte
//     target slot within 2 GiB found in a gap of /proc/self/maps and mapped
//     there with MAP_FIXED, and the displaced instructions relocated to a
//     trampoline (the backup) that jumps back after them.
//   The hooks record their arguments, and a thread_local counter (initial-exec
//     TLS through %fs, which needs the thread set up for loaded code), then
//     call the backup.

#include <dlfcn.h>
#include <jni.h>
#include <errno.h>
#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <map>
#include <string>
#include <vector>

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {

// --- ElfImg -----------------------------------------------------------------------

struct Img {
  uintptr_t base = 0;
  std::string path;
  std::vector<uint8_t> file;
  const Elf64_Sym* dynsym = nullptr;
  const char* strtab = nullptr;
  const Elf64_Sym* symtab = nullptr;
  size_t symtab_count = 0;
  const char* symstr = nullptr;
  int64_t bias = -4396;
  uint32_t nbucket = 0;
  const uint32_t* bucket = nullptr;
  const uint32_t* chain = nullptr;
  uint32_t gnu_nbucket = 0, gnu_symndx = 0, gnu_bloom_size = 0, gnu_shift2 = 0;
  const uint64_t* gnu_bloom = nullptr;
  const uint32_t* gnu_bucket = nullptr;
  const uint32_t* gnu_chain = nullptr;
  std::map<std::string, const Elf64_Sym*> linear;
};
Img g_img;
char g_perms[8];

uint32_t GnuHash(const char* s) {
  uint32_t h = 5381;
  for (; *s; ++s) h += (h << 5) + static_cast<uint8_t>(*s);
  return h;
}
uint32_t ElfHash(const char* s) {
  uint32_t h = 0, g;
  for (; *s; ++s) {
    h = (h << 4) + static_cast<uint8_t>(*s);
    g = h & 0xf0000000u;
    h ^= g;
    h ^= g >> 24;
  }
  return h;
}

bool FindBase() {
  FILE* maps = fopen("/proc/self/maps", "r");
  if (!maps) return false;
  struct Entry { uintptr_t start; char perms[5]; std::string path; };
  std::vector<Entry> list;
  char line[512];
  while (fgets(line, sizeof line, maps)) {
    unsigned long long start;
    char path[256] = {0};
    char p[5] = {0};
    if (sscanf(line, "%llx-%*x %4s %*x %*s %*d %255s", &start, p, path) == 3 &&
        strstr(path, "libart.so") != nullptr) {
      Entry e{static_cast<uintptr_t>(start), {}, path};
      memcpy(e.perms, p, 5);
      list.push_back(e);
    }
  }
  fclose(maps);
  const Entry* found = nullptr;
  for (size_t i = 0; i + 1 < list.size() && !found; ++i) {
    if (!strcmp(list[i].perms, "r--p") && !strcmp(list[i + 1].perms, "r-xp")) found = &list[i];
  }
  for (size_t i = 0; i < list.size() && !found; ++i) {
    if (!strcmp(list[i].perms, "r-xp")) found = &list[i];
  }
  for (size_t i = 0; i < list.size() && !found; ++i) {
    if (!strcmp(list[i].perms, "r--p")) found = &list[i];
  }
  if (!found) return false;
  g_img.base = found->start;
  g_img.path = found->path;
  memcpy(g_perms, found->perms, 5);
  return true;
}

bool Parse() {
  int fd = open(g_img.path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  off_t size = lseek(fd, 0, SEEK_END);
  if (size <= 0) {
    close(fd);
    return false;
  }
  void* map = mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (map == MAP_FAILED) return false;
  const auto* bytes = static_cast<const uint8_t*>(map);
  g_img.file.assign(bytes, bytes + size);
  munmap(map, static_cast<size_t>(size));
  const uint8_t* h = g_img.file.data();
  const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(h);
  const auto* sh = reinterpret_cast<const Elf64_Shdr*>(h + eh->e_shoff);
  const char* names = reinterpret_cast<const char*>(h + sh[eh->e_shstrndx].sh_offset);
  const Elf64_Shdr* dynsym = nullptr;
  const Elf64_Shdr* strtab = nullptr;
  for (int i = 0; i < eh->e_shnum; ++i) {
    const Elf64_Shdr& s = sh[i];
    const char* name = names + s.sh_name;
    switch (s.sh_type) {
      case SHT_DYNSYM:
        if (g_img.bias == -4396) dynsym = &s;
        break;
      case SHT_SYMTAB:
        if (!strcmp(name, ".symtab")) {
          g_img.symtab = reinterpret_cast<const Elf64_Sym*>(h + s.sh_offset);
          g_img.symtab_count = s.sh_size / s.sh_entsize;
        }
        break;
      case SHT_STRTAB:
        if (g_img.bias == -4396) strtab = &s;
        if (!strcmp(name, ".strtab")) g_img.symstr = reinterpret_cast<const char*>(h + s.sh_offset);
        break;
      case SHT_PROGBITS:
        if (!strtab || !dynsym) break;
        if (g_img.bias == -4396) {
          g_img.bias = static_cast<int64_t>(s.sh_addr) - static_cast<int64_t>(s.sh_offset);
        }
        break;
      case SHT_HASH: {
        const auto* d = reinterpret_cast<const uint32_t*>(h + s.sh_offset);
        g_img.nbucket = d[0];
        g_img.bucket = d + 2;
        g_img.chain = g_img.bucket + g_img.nbucket;
        break;
      }
      case SHT_GNU_HASH: {
        const auto* d = reinterpret_cast<const uint32_t*>(h + s.sh_offset);
        g_img.gnu_nbucket = d[0];
        g_img.gnu_symndx = d[1];
        g_img.gnu_bloom_size = d[2];
        g_img.gnu_shift2 = d[3];
        g_img.gnu_bloom = reinterpret_cast<const uint64_t*>(d + 4);
        g_img.gnu_bucket = reinterpret_cast<const uint32_t*>(g_img.gnu_bloom + g_img.gnu_bloom_size);
        g_img.gnu_chain = g_img.gnu_bucket + g_img.gnu_nbucket - g_img.gnu_symndx;
        break;
      }
      default:
        break;
    }
  }
  if (!dynsym || !strtab || g_img.bias == -4396) return false;
  g_img.dynsym = reinterpret_cast<const Elf64_Sym*>(h + dynsym->sh_offset);
  g_img.strtab = reinterpret_cast<const char*>(h + strtab->sh_offset);
  for (size_t i = 0; g_img.symtab && g_img.symstr && i < g_img.symtab_count; ++i) {
    const Elf64_Sym& s = g_img.symtab[i];
    const int type = ELF64_ST_TYPE(s.st_info);
    if ((type == STT_FUNC || type == STT_OBJECT) && s.st_size) g_img.linear[g_img.symstr + s.st_name] = &s;
  }
  return true;
}

uint64_t GnuLookup(const char* name) {
  if (g_img.gnu_nbucket == 0 || g_img.gnu_bloom_size == 0) return 0;
  const uint32_t hash = GnuHash(name);
  const uint64_t word = g_img.gnu_bloom[(hash / 64) % g_img.gnu_bloom_size];
  const uint64_t mask = (uint64_t{1} << (hash % 64)) | (uint64_t{1} << ((hash >> g_img.gnu_shift2) % 64));
  if ((mask & word) != mask) return 0;
  uint32_t index = g_img.gnu_bucket[hash % g_img.gnu_nbucket];
  if (index < g_img.gnu_symndx) return 0;
  do {
    const Elf64_Sym* sym = g_img.dynsym + index;
    if (((g_img.gnu_chain[index] ^ hash) >> 1) == 0 && !strcmp(name, g_img.strtab + sym->st_name)) {
      return sym->st_value;
    }
  } while ((g_img.gnu_chain[index++] & 1) == 0);
  return 0;
}

uint64_t ElfLookup(const char* name) {
  if (g_img.nbucket == 0) return 0;
  for (uint32_t n = g_img.bucket[ElfHash(name) % g_img.nbucket]; n != 0; n = g_img.chain[n]) {
    if (!strcmp(name, g_img.strtab + g_img.dynsym[n].st_name)) return g_img.dynsym[n].st_value;
  }
  return 0;
}

// Which lookup found the last symbol: 1 gnu hash, 2 elf hash, 3 .symtab.
int g_how = 0;

void* Symbol(const char* name) {
  uint64_t offset = GnuLookup(name);
  g_how = 1;
  if (!offset) {
    offset = ElfLookup(name);
    g_how = 2;
  }
  if (!offset) {
    auto it = g_img.linear.find(name);
    offset = it != g_img.linear.end() ? it->second->st_value : 0;
    g_how = 3;
  }
  if (!offset) {
    g_how = 0;
    return nullptr;
  }
  return reinterpret_cast<void*>(g_img.base + offset - static_cast<uint64_t>(g_img.bias));
}

// --- Dobby's x86-64 hook ------------------------------------------------------------

// Lengths of the instructions an inline hook displaces here (the stand-in's
// prologue), as Dobby's x86 decoder reads them; 0 for one this test does not
// decode (the hook then fails). Dobby takes the multi-byte NOP 0F 1F /0 (and
// 0F 19-0F 1E) for two bytes without a ModRM: a prologue holding one would be
// relocated wrongly, as it is here, and the backup would fail.
size_t InstructionLength(const uint8_t* p) {
  if (p[0] == 0x55 || p[0] == 0x5d || p[0] == 0x90) return 1;            // push/pop rbp, nop
  if (p[0] == 0x48 && p[1] == 0x89 && p[2] == 0xe5) return 3;            // mov rbp, rsp
  if (p[0] == 0x0f && p[1] >= 0x19 && p[1] <= 0x1f) return 2;            // Dobby's "nop"
  if (p[0] == 0x66 && p[1] == 0x0f && p[2] >= 0x19 && p[2] <= 0x1f) return 3;
  return 0;
}

struct Region { uintptr_t start, end; };

std::vector<Region> Layout() {
  std::vector<Region> out;
  FILE* f = fopen("/proc/self/maps", "r");
  if (!f) return out;
  char line[1024];
  while (fgets(line, sizeof line, f)) {
    unsigned long long a, b;
    if (sscanf(line, "%llx-%llx", &a, &b) == 2) out.push_back({static_cast<uintptr_t>(a), static_cast<uintptr_t>(b)});
  }
  fclose(f);
  return out;
}

uintptr_t g_near_page = 0;
uintptr_t g_near_cursor = 0;
int g_near_error = 0;

// NearMemoryAllocator::allocateNearBlockFromUnusedRegion, for one 8-byte slot
// within 2 GiB of `pos`: the first gap between the maps' regions that reaches
// into [pos - 2 GiB, pos + 2 GiB], at the later of its start and pos - 2 GiB,
// mapped with MAP_FIXED; later slots come from that page while in range.
uintptr_t NearSlot(uintptr_t pos) {
  const uintptr_t range = uintptr_t{2} << 30;
  const uintptr_t lo = pos - range, hi = pos + range;
  // allocateNearBlockFromDefaultAllocator: the arena already mapped, from the
  // later of its cursor and pos - 2 GiB.
  if (g_near_page) {
    const uintptr_t start = g_near_cursor > lo ? g_near_cursor : lo;
    if (start + 8 <= g_near_page + 4096 && start + 8 <= hi) {
      g_near_cursor = start + 8;
      return start;
    }
  }
  std::vector<Region> regions = Layout();
  uintptr_t unused = 0;
  for (size_t i = 0; i + 1 < regions.size(); ++i) {
    uintptr_t start = regions[i].end, end = regions[i + 1].start;
    if (end < lo || start > hi) continue;
    start &= ~uintptr_t{3};
    if (start < lo) start = lo;
    if (end > hi) end = hi;
    if (start >= end || end - start < 8) continue;
    unused = start;
    break;
  }
  if (!unused) return 0;
  const uintptr_t page = unused & ~uintptr_t{4095};
  void* p = mmap(reinterpret_cast<void*>(page), 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (p == MAP_FAILED || p != reinterpret_cast<void*>(page)) {
    g_near_error = errno;
    return 0;
  }
  if (mprotect(p, 4096, PROT_READ | PROT_WRITE) != 0) return 0;
  g_near_page = page;
  g_near_cursor = unused + 8;
  return unused;
}

// DobbyHook(target, replace, &backup) on x86-64.
int Hook(void* target, void* replace, void** backup) {
  auto* code = static_cast<uint8_t*>(target);
  size_t displaced = 0;
  while (displaced < 6) {
    const size_t n = InstructionLength(code + displaced);
    if (!n) return -1;
    displaced += n;
  }
  const uintptr_t slot = NearSlot(reinterpret_cast<uintptr_t>(code) + 6);
  if (!slot) return -2;
  *reinterpret_cast<void**>(slot) = replace;
  auto* trampoline = static_cast<uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (trampoline == MAP_FAILED) return -3;
  memcpy(trampoline, code, displaced);
  uint8_t* back = trampoline + displaced;
  back[0] = 0xff;
  back[1] = 0x25;
  memset(back + 2, 0, 4);
  const uintptr_t resume = reinterpret_cast<uintptr_t>(code) + displaced;
  memcpy(back + 6, &resume, 8);
  uint8_t jump[6] = {0xff, 0x25};
  const int32_t disp = static_cast<int32_t>(static_cast<int64_t>(slot) -
                                            static_cast<int64_t>(reinterpret_cast<uintptr_t>(code) + 6));
  memcpy(jump + 2, &disp, 4);
  // DobbyCodePatch: the page RWX, the bytes, the page back to RX.
  const uintptr_t page = reinterpret_cast<uintptr_t>(code) & ~uintptr_t{4095};
  if (mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return -4;
  memcpy(code, jump, sizeof jump);
  if (mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_EXEC) != 0) return -5;
  __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code) + 6);
  *backup = trampoline;
  return 0;
}

// --- the hooks ---------------------------------------------------------------------

thread_local int t_hook_calls = 0;  // initial-exec TLS: %fs, set up per thread

uint64_t g_args[6][4];
int g_calls[6];
int g_tls_calls[6];

void* g_backup[6];

#define RECORD(i, a, b, c, d)                                   \
  g_args[i][0] = (uint64_t)(a);                                 \
  g_args[i][1] = (uint64_t)(b);                                 \
  g_args[i][2] = (uint64_t)(c);                                 \
  g_args[i][3] = (uint64_t)(d);                                 \
  ++g_calls[i];                                                 \
  g_tls_calls[i] = ++t_hook_calls

uint64_t g_status_mask = 0;

void SetStatusHook(uint64_t h, uint8_t status, void* self) {
  if (status < 64) g_status_mask |= uint64_t{1} << status;
  RECORD(0, h, status, self, 0);
  reinterpret_cast<void (*)(uint64_t, uint8_t, void*)>(g_backup[0])(h, status, self);
}
const void* RegisterNativeHook(void* linker, void* self, void* method, const void* code) {
  RECORD(1, linker, self, method, code);
  return reinterpret_cast<const void* (*)(void*, void*, void*, const void*)>(g_backup[1])(linker, self, method, code);
}
void UnregisterNativeHook(void* linker, void* self, void* method) {
  RECORD(2, linker, self, method, 0);
  reinterpret_cast<void (*)(void*, void*, void*)>(g_backup[2])(linker, self, method);
}
void FixupHook(void* linker, void* self, uint64_t klass) {
  RECORD(3, linker, self, klass, 0);
  reinterpret_cast<void (*)(void*, void*, uint64_t)>(g_backup[3])(linker, self, klass);
}
void DoCollectionHook(void* cache, void* self) {
  RECORD(4, cache, self, 0, 0);
  reinterpret_cast<void (*)(void*, void*)>(g_backup[4])(cache, self);
}
bool ProcessProfilingInfoHook(void* saver, bool force, uint16_t* n) {
  RECORD(5, saver, force, n, 0);
  return reinterpret_cast<bool (*)(void*, bool, uint16_t*)>(g_backup[5])(saver, force, n);
}

const char* const kHookSymbols[6] = {
    "_ZN3art6mirror5Class9SetStatusENS_6HandleIS1_EENS_11ClassStatusEPNS_6ThreadE",
    "_ZN3art11ClassLinker14RegisterNativeEPNS_6ThreadEPNS_9ArtMethodEPKv",
    "_ZN3art11ClassLinker16UnregisterNativeEPNS_6ThreadEPNS_9ArtMethodE",
    "_ZN3art11ClassLinker22FixupStaticTrampolinesEPNS_6ThreadENS_6ObjPtrINS_6mirror5ClassEEE",
    "_ZN3art3jit12JitCodeCache12DoCollectionEPNS_6ThreadE",
    "_ZN3art12ProfileSaver20ProcessProfilingInfoEbPt",
};
void* const kHooks[6] = {
    reinterpret_cast<void*>(&SetStatusHook),    reinterpret_cast<void*>(&RegisterNativeHook),
    reinterpret_cast<void*>(&UnregisterNativeHook), reinterpret_cast<void*>(&FixupHook),
    reinterpret_cast<void*>(&DoCollectionHook), reinterpret_cast<void*>(&ProcessProfilingInfoHook),
};

}  // namespace

EXPORT int gesher_lsplant_find(void) {
  g_img = Img();
  if (!FindBase()) return -1;
  if (!Parse()) return -2;
  return 0;
}
EXPORT const char* gesher_lsplant_path(void) { return g_img.path.c_str(); }
EXPORT const char* gesher_lsplant_perms(void) { return g_perms; }
EXPORT uintptr_t gesher_lsplant_base(void) { return g_img.base; }
EXPORT int64_t gesher_lsplant_bias(void) { return g_img.bias; }
EXPORT void* gesher_lsplant_symbol(const char* name) { return Symbol(name); }
EXPORT int gesher_lsplant_symbol_how(void) { return g_how; }

// Every hook in kHookSymbols order: `which` selects them (bit i), so that a
// test can leave one unhooked.
EXPORT int gesher_lsplant_hook(int which) {
  for (int i = 0; i < 6; ++i) {
    if (!(which & (1 << i)) || g_backup[i]) continue;
    void* target = Symbol(kHookSymbols[i]);
    if (!target) return -100 - i;
    const int r = Hook(target, kHooks[i], &g_backup[i]);
    if (r) return r * 10 - i;
  }
  return 0;
}
EXPORT uintptr_t gesher_lsplant_near_page(void) { return g_near_page; }
EXPORT int gesher_lsplant_near_error(void) { return g_near_error; }
EXPORT int gesher_lsplant_hook_calls(int i) { return g_calls[i]; }
EXPORT int gesher_lsplant_hook_tls_calls(int i) { return g_tls_calls[i]; }
EXPORT uint64_t gesher_lsplant_hook_arg(int i, int n) { return g_args[i][n]; }

// --- the calls -------------------------------------------------------------------
// Results for the host test (it checks what ART's side received itself).
struct CallResults {
  const char* shorty;
  void* thread;
  const char* descriptor_short;  // into the dex file (the fake's own buffer)
  int descriptor_short_size;     // the storage's size afterwards (untouched: 0)
  char descriptor_long[96];      // built in the std::string
  int descriptor_long_owned;     // it points into the std::string
  char descriptor_small[32];     // a short one built in the std::string
  int descriptor_small_owned;
  const void* class_def;
  char pretty[128];
  void* runtime_instance;
  void* bridge;
  int debug_state_offset;        // found in a zeroed buffer, as LSPlant finds it
};

EXPORT int gesher_lsplant_call_all(CallResults* r, void* env, void* method_id, void* klass_dex,
                                   void* klass_built, void* klass_small, void* runtime_probe_base) {
  memset(r, 0, sizeof *r);
  auto shorty = reinterpret_cast<const char* (*)(void*, void*)>(
      Symbol("_ZN3artL15GetMethodShortyEP7_JNIEnvP10_jmethodID"));
  auto current = reinterpret_cast<void* (*)()>(Symbol("_ZN3art6Thread14CurrentFromGdbEv"));
  auto descriptor = reinterpret_cast<const char* (*)(void*, std::string*)>(Symbol(
      "_ZN3art6mirror5Class13GetDescriptorEPNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_"
      "9allocatorIcEEEE"));
  auto class_def = reinterpret_cast<const void* (*)(void*)>(Symbol("_ZN3art6mirror5Class11GetClassDefEv"));
  auto debug_state = reinterpret_cast<void (*)(void*, int)>(
      Symbol("_ZN3art7Runtime20SetRuntimeDebugStateENS0_17RuntimeDebugStateE"));
  auto suspend_c2 = reinterpret_cast<void (*)(void*, const char*, bool)>(Symbol("_ZN3art16ScopedSuspendAllC2EPKcb"));
  auto suspend_d2 = reinterpret_cast<void (*)(void*)>(Symbol("_ZN3art16ScopedSuspendAllD2Ev"));
  auto gc_c2 = reinterpret_cast<void (*)(void*, void*, int, int)>(Symbol(
      "_ZN3art2gc23ScopedGCCriticalSectionC2EPNS_6ThreadENS0_7GcCauseENS0_13CollectorTypeE"));
  auto gc_d2 = reinterpret_cast<void (*)(void*)>(Symbol("_ZN3art2gc23ScopedGCCriticalSectionD2Ev"));
  auto move = reinterpret_cast<void (*)(void*, void*, void*)>(
      Symbol("_ZN3art3jit12JitCodeCache18MoveObsoleteMethodEPNS_9ArtMethodES3_"));
  auto trusted = reinterpret_cast<void (*)(void*, void*, void*)>(
      Symbol("_ZN3artL18DexFile_setTrustedEP7_JNIEnvP7_jclassP8_jobject"));
  auto pretty = reinterpret_cast<std::string (*)(void*, bool)>(Symbol("_ZN3art9ArtMethod12PrettyMethodEPS0_b"));
  auto instance = reinterpret_cast<void**>(Symbol("_ZN3art7Runtime9instance_E"));
  void* bridge = Symbol("art_quick_to_interpreter_bridge");
  if (!shorty || !current || !descriptor || !class_def || !debug_state || !suspend_c2 || !suspend_d2 ||
      !gc_c2 || !gc_d2 || !move || !trusted || !pretty || !instance || !bridge) {
    return -1;
  }
  r->shorty = shorty(env, method_id);
  r->thread = current();
  {
    std::string storage;
    r->descriptor_short = descriptor(klass_dex, &storage);
    r->descriptor_short_size = static_cast<int>(storage.size());
  }
  {
    std::string storage;
    const char* d = descriptor(klass_built, &storage);
    r->descriptor_long_owned = d == storage.c_str();
    snprintf(r->descriptor_long, sizeof r->descriptor_long, "%s", storage.c_str());
  }  // freed here by this library's operator delete
  {
    std::string storage = "a previous value that is long enough to be on the heap";
    const char* d = descriptor(klass_small, &storage);
    r->descriptor_small_owned = d == storage.c_str() && storage.size() == strlen(d);
    snprintf(r->descriptor_small, sizeof r->descriptor_small, "%s", storage.c_str());
  }
  r->class_def = class_def(klass_dex);
  // LSPlant's Runtime::Init: the debug state's offset in a zeroed buffer.
  {
    static uint8_t fake[4096];
    memset(fake, 0, sizeof fake);
    debug_state(fake, 1);  // kJavaDebuggable
    r->debug_state_offset = -1;
    for (int i = 0; i < 4096; ++i) {
      if (fake[i] == 1) {
        r->debug_state_offset = i;
        break;
      }
    }
    debug_state(runtime_probe_base, 2);
  }
  {
    // ScopedGCCriticalSection(self, kGcCauseDebugger, kCollectorTypeDebugger)
    // then ScopedSuspendAll, in LSPlant's 24-byte and 1-byte objects.
    alignas(8) uint8_t gc[24];
    alignas(8) uint8_t suspend[1];
    gc_c2(gc, reinterpret_cast<void*>(0x7101), 10, 9);
    suspend_c2(suspend, "gesher test", true);
    suspend_d2(suspend);
    gc_d2(gc);
  }
  move(reinterpret_cast<void*>(0x7201), reinterpret_cast<void*>(0x7202), reinterpret_cast<void*>(0x7203));
  trusted(env, reinterpret_cast<void*>(0x7301), reinterpret_cast<void*>(0x7302));
  {
    std::string s = pretty(reinterpret_cast<void*>(0x7401), true);
    snprintf(r->pretty, sizeof r->pretty, "%s", s.c_str());
  }
  r->runtime_instance = *instance;
  r->bridge = bridge;
  return 0;
}

// The permissions /proc/self/maps shows for a page of `path` mapped read-only,
// MAP_SHARED or MAP_PRIVATE.
EXPORT int gesher_lsplant_file_mapping_perms(const char* path, int shared, char* out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  void* p = mmap(nullptr, 4096, PROT_READ, shared ? MAP_SHARED : MAP_PRIVATE, fd, 0);
  close(fd);
  if (p == MAP_FAILED) return -2;
  int result = -3;
  FILE* maps = fopen("/proc/self/maps", "r");
  char line[1024];
  while (maps && fgets(line, sizeof line, maps)) {
    unsigned long long start, end;
    char perms[8];
    if (sscanf(line, "%llx-%llx %7s", &start, &end, perms) == 3 &&
        start <= reinterpret_cast<uintptr_t>(p) && reinterpret_cast<uintptr_t>(p) < end) {
      memcpy(out, perms, 5);
      result = 0;
      break;
    }
  }
  if (maps) fclose(maps);
  munmap(p, 4096);
  return result;
}

// --- ART's own dispatch, from Java (tests/native/java/gesher/ArtLayerDispatchTest.java)
// The VM loads this library with System.load; these natives drive the same
// resolution and hooks, and ART makes the calls.

namespace {

jint JNICALL RegisteredAdd(JNIEnv*, jclass, jint a, jint b) { return a + b; }

}  // namespace

EXPORT jint Java_gesher_ArtLayerDispatchTest_find(JNIEnv*, jclass) { return gesher_lsplant_find(); }
EXPORT jint Java_gesher_ArtLayerDispatchTest_hook(JNIEnv*, jclass, jint which) {
  return gesher_lsplant_hook(which);
}
EXPORT jint Java_gesher_ArtLayerDispatchTest_hookCalls(JNIEnv*, jclass, jint i) {
  return i >= 0 && i < 6 ? g_calls[i] : -1;
}
EXPORT jlong Java_gesher_ArtLayerDispatchTest_hookArg(JNIEnv*, jclass, jint i, jint n) {
  return i >= 0 && i < 6 && n >= 0 && n < 4 ? static_cast<jlong>(g_args[i][n]) : 0;
}
EXPORT jlong Java_gesher_ArtLayerDispatchTest_statusMask(JNIEnv*, jclass) {
  return static_cast<jlong>(g_status_mask);
}
namespace {
int g_register_delta = -1;
bool g_register_method = false;
}  // namespace

// RegisterNatives for registeredAdd: the hook's calls during it, and whether the
// ArtMethod it saw is that method's (a jmethodID is the ArtMethod).
EXPORT jboolean Java_gesher_ArtLayerDispatchTest_registerAdd(JNIEnv* env, jclass, jclass c) {
  const JNINativeMethod methods[] = {
      {"registeredAdd", "(II)I", reinterpret_cast<void*>(&RegisteredAdd)}};
  jmethodID id = env->GetStaticMethodID(c, "registeredAdd", "(II)I");
  const int before = g_calls[1];
  const bool ok = env->RegisterNatives(c, methods, 1) == JNI_OK;
  g_register_delta = g_calls[1] - before;
  g_register_method = g_args[1][2] == reinterpret_cast<uint64_t>(id);
  return ok ? JNI_TRUE : JNI_FALSE;
}
EXPORT jint Java_gesher_ArtLayerDispatchTest_registerDelta(JNIEnv*, jclass) { return g_register_delta; }
EXPORT jboolean Java_gesher_ArtLayerDispatchTest_registerMethod(JNIEnv*, jclass) {
  return g_register_method ? JNI_TRUE : JNI_FALSE;
}
EXPORT jboolean Java_gesher_ArtLayerDispatchTest_unregister(JNIEnv* env, jclass, jclass c) {
  return env->UnregisterNatives(c) == JNI_OK ? JNI_TRUE : JNI_FALSE;
}
