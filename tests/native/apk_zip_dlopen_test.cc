// Libraries stored in an APK, opened by "<apk>!/<entry>" paths as bionic's
// linker opens them (compat/bionic/zip_library.cc, issue #695): through
// gesher-base's dlopen (what System.load reaches; compat/posix/src/dlfcn.cc)
// and through the bionic shim's dlopen (an app library's own dlopen,
// compat/bionic/shim.cc). The APKs are written here with libziparchive's
// ZipWriter around apk_zip_lib.so (built with the NDK by native-libs.yml):
//   - a STORED entry at a 4096-aligned offset (zipalign -p) loads, its
//     constructor runs, its exports work, a second open returns the same
//     handle, and dladdr/dl_iterate_phdr name it "<apk realpath>!/<entry>";
//     its segments are views of the APK (not copies) where gesher-base can map
//     file views at 4 KiB granularity;
//   - a missing APK or entry, a DEFLATED or misaligned entry and a path of
//     512 bytes or more fail with bionic's `library "<path>" not found`;
//   - a library of the same base name loaded from a directory is another
//     object than the APK's.
// Usage: apk_zip_dlopen_test <apk_zip_lib.so> [work directory]
#include "extra_bionic.h"

#include <gesher/bionic_shim.h>
#include <gesher/elf_dlopen.h>
#include <gesher/elf_loader.h>

#include <ziparchive/zip_archive.h>
#include <ziparchive/zip_writer.h>

#include <dlfcn.h>
#include <windows.h>
#include <psapi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(__x86_64__)
#define SYSV __attribute__((sysv_abi))
#else
#define SYSV
#endif

extern "C" int gesher_mmap_placeholders(void);

namespace {

namespace elf = gesher::elf;

int checks, failures;
void Check(const std::string& name, bool ok, const std::string& detail = std::string()) {
  ++checks;
  if (!ok) ++failures;
  std::printf("apk-zip: %s %s", ok ? "PASS" : "FAIL", name.c_str());
  if (!ok && !detail.empty()) std::printf(" (%s)", detail.c_str());
  std::printf("\n");
  std::fflush(stdout);
}

std::string Error() {
  const char* e = dlerror();
  return e != nullptr ? e : std::string();
}

bool EndsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// What dalvikvm's JNI bridge registers with gesher-base's dlopen for ELF
// objects (jni_bridge.cc ElfOpen, without its JNI and ART parts, which need
// ART: gesher.ApkZipTest checks the bridge itself through System.load): a
// "zip!/entry" path through the bionic shim's zip lookup, else the file.
void* TestOpen(const char* path, int flags, char* error, size_t error_size) {
  elf::Library* lib = nullptr;
  std::string message;
  elf::LoadOptions zip_options;
  zip_options.search_paths = gesher::bionic::LibraryDirectories();
  const auto mode = (flags & RTLD_NOLOAD) != 0 ? gesher::bionic::ZipLibraryMode::kNoLoad
                                               : gesher::bionic::ZipLibraryMode::kLoad;
  if (gesher::bionic::LoadZipLibrary(path, zip_options, mode, &lib, &message) ==
      gesher::bionic::ZipLibraryResult::kNotHandled) {
    lib = elf::Load(path, &message);
  }
  if (lib == nullptr) std::snprintf(error, error_size, "%s", message.c_str());
  return lib;
}
void* TestSym(void* handle, const char* symbol) {
  return elf::Lookup(static_cast<elf::Library*>(handle), symbol);
}
int TestClose(void* handle) {
  elf::Close(static_cast<elf::Library*>(handle));
  return 0;
}
const gesher_elf_dlopen_ops kOps = {&TestOpen, &TestSym, &TestClose};

std::vector<char> ReadFile(const std::string& path) {
  std::vector<char> bytes;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return bytes;
  char buffer[65536];
  size_t n;
  while ((n = std::fread(buffer, 1, sizeof(buffer), f)) > 0) bytes.insert(bytes.end(), buffer, buffer + n);
  std::fclose(f);
  return bytes;
}

enum class Store { kAligned, kDeflated, kMisaligned };

// An APK: a small DEFLATED entry first (so the library is not at offset 0),
// then `entry` holding `library` as `store` says.
bool WriteApk(const std::string& path, const std::string& entry, const std::vector<char>& library,
              Store store) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return false;
  bool ok;
  {
    ZipWriter writer(f);
    static const char kManifest[] = "<manifest package=\"com.gesher.apkzip\"/>\n";
    ok = writer.StartEntry("AndroidManifest.xml", ZipWriter::kCompress) == 0 &&
         writer.WriteBytes(kManifest, sizeof(kManifest) - 1) == 0 && writer.FinishEntry() == 0;
    if (ok && store == Store::kMisaligned) {
      ok = writer.StartEntry("pad.bin", 0) == 0 && writer.WriteBytes("xyz", 3) == 0 &&
           writer.FinishEntry() == 0;
    }
    if (ok) {
      int32_t started = store == Store::kAligned  ? writer.StartAlignedEntry(entry, 0, 4096)
                        : store == Store::kDeflated ? writer.StartEntry(entry, ZipWriter::kCompress)
                                                    : writer.StartEntry(entry, 0);
      ok = started == 0 && writer.WriteBytes(library.data(), library.size()) == 0 &&
           writer.FinishEntry() == 0;
    }
    ok = ok && writer.Finish() == 0;
  }
  return std::fclose(f) == 0 && ok;
}

// The entry as libziparchive reads it back: its method and data offset.
bool EntryLayout(const std::string& apk, const std::string& entry, uint16_t* method, int64_t* offset) {
  ZipArchiveHandle handle = nullptr;
  if (OpenArchive(apk.c_str(), &handle) != 0) {
    CloseArchive(handle);
    return false;
  }
  ZipEntry64 data;
  const bool found = FindEntry(handle, entry, &data) == 0;
  if (found) {
    *method = data.method;
    *offset = data.offset;
  }
  CloseArchive(handle);
  return found;
}

std::string NotFound(const std::string& path) {
  return "dlopen failed: library \"" + path + "\" not found";
}

std::string NotLoaded(const std::string& path) {
  return "dlopen failed: library \"" + path + "\" wasn't loaded and RTLD_NOLOAD prevented it";
}

// Removes `dir` and what is in it, as far as Windows lets it: the APKs whose
// libraries stay loaded (mapped) may remain until the process ends.
void RemoveTree(const std::string& dir) {
  WIN32_FIND_DATAA data;
  HANDLE find = FindFirstFileA((dir + "/*").c_str(), &data);
  if (find != INVALID_HANDLE_VALUE) {
    do {
      const std::string name = data.cFileName;
      if (name == "." || name == "..") continue;
      const std::string child = dir + "/" + name;
      if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        RemoveTree(child);
      } else {
        DeleteFileA(child.c_str());
      }
    } while (FindNextFileA(find, &data));
    FindClose(find);
  }
  RemoveDirectoryA(dir.c_str());
}

// Earlier runs' directories (left while their APKs were mapped), except the
// ones of processes still running.
void RemoveStaleTrees(const std::string& parent) {
  WIN32_FIND_DATAA data;
  HANDLE find = FindFirstFileA((parent + "gesher-apk-zip-*").c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) return;
  do {
    if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
    const DWORD pid = std::strtoul(data.cFileName + std::strlen("gesher-apk-zip-"), nullptr, 10);
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    const bool running = process != nullptr && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    if (process != nullptr) CloseHandle(process);
    if (!running) RemoveTree(parent + data.cFileName);
  } while (FindNextFileA(find, &data));
  FindClose(find);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <apk_zip_lib.so> [work directory]\n", argv[0]);
    return 2;
  }
  gesher::bionic::InstallBionicShim();
  gesher_set_elf_dlopen(&kOps);
  const std::vector<char> library = ReadFile(argv[1]);
  Check("the fixture library is readable", library.size() > 64, argv[1]);
  if (library.size() <= 64) return 1;

  std::string dir;
  if (argc >= 3) {
    dir = argv[2];
  } else {
    char temp[MAX_PATH];
    const DWORD n = GetTempPathA(MAX_PATH, temp);
    if (n == 0 || n >= MAX_PATH) return 2;
    dir = std::string(temp);
  }
  for (char& c : dir) {
    if (c == '\\') c = '/';
  }
  if (!dir.empty() && dir.back() != '/') dir += '/';
  RemoveStaleTrees(dir);
  dir += "gesher-apk-zip-" + std::to_string(GetCurrentProcessId());
  CreateDirectoryA(dir.c_str(), nullptr);

  const std::string entry = "assets/lspatch/so/x86_64/libapkzip.so";
  const std::string good = dir + "/base.apk";
  const std::string deflated = dir + "/deflated.apk";
  const std::string misaligned = dir + "/misaligned.apk";
  Check("the test APKs are written",
        WriteApk(good, entry, library, Store::kAligned) &&
            WriteApk(deflated, entry, library, Store::kDeflated) &&
            WriteApk(misaligned, entry, library, Store::kMisaligned));
  uint16_t method = 0xffff;
  int64_t offset = -1;
  Check("base.apk stores the library at a non-zero 4096-aligned offset",
        EntryLayout(good, entry, &method, &offset) && method == kCompressStored && offset > 0 &&
            offset % 4096 == 0,
        "method " + std::to_string(method) + ", offset " + std::to_string(offset));
  method = 0xffff;
  Check("deflated.apk compresses it", EntryLayout(deflated, entry, &method, &offset) &&
                                          method == kCompressDeflated);
  method = 0xffff;
  Check("misaligned.apk stores it at an offset that is not 4096-aligned",
        EntryLayout(misaligned, entry, &method, &offset) && method == kCompressStored &&
            offset % 4096 != 0,
        "offset " + std::to_string(offset));

  // --- through gesher-base's dlopen (System.load) ---------------------------
  const std::string path = good + "!/" + entry;
  void* handle = dlopen(path.c_str(), RTLD_NOW);
  std::string e = Error();
  Check("dlopen(\"base.apk!/" + entry + "\") loads the stored library", handle != nullptr, e);
  if (handle == nullptr) {
    std::printf("apk-zip: %d checks, %d failures\n", checks, failures);
    return 1;
  }
  auto init_value = reinterpret_cast<int (SYSV*)()>(dlsym(handle, "apk_zip_init_value"));
  Check("its constructor ran and its exports work", init_value != nullptr && init_value() == 695);
  void* again = dlopen(path.c_str(), RTLD_NOW);
  Check("a second dlopen returns the same handle", again == handle);
  const std::string unnormalized = good + "!/assets//lspatch/./so/x86_64/../x86_64/libapkzip.so";
  void* same = dlopen(unnormalized.c_str(), RTLD_NOW);
  Check("a path that normalizes to the same entry returns the same handle", same == handle,
        Error());

  auto dladdr_name = reinterpret_cast<const char* (SYSV*)()>(dlsym(handle, "apk_zip_dladdr_name"));
  auto phdr_name = reinterpret_cast<const char* (SYSV*)()>(dlsym(handle, "apk_zip_phdr_name"));
  const std::string suffix = "/base.apk!/" + entry;
  const char* name = dladdr_name != nullptr ? dladdr_name() : nullptr;
  Check("dladdr names it <apk realpath>!/<entry>", name != nullptr && EndsWith(name, suffix),
        name != nullptr ? name : "(null)");
  name = phdr_name != nullptr ? phdr_name() : nullptr;
  Check("dl_iterate_phdr names it <apk realpath>!/<entry>", name != nullptr && EndsWith(name, suffix),
        name != nullptr ? name : "(null)");

  if (gesher_mmap_placeholders() != 0) {
    MEMORY_BASIC_INFORMATION info{};
    wchar_t mapped[MAX_PATH] = {};
    const bool queried = VirtualQuery(reinterpret_cast<void*>(init_value), &info, sizeof(info)) != 0;
    const bool named = GetMappedFileNameW(GetCurrentProcess(), reinterpret_cast<void*>(init_value),
                                          mapped, MAX_PATH) != 0;
    const std::wstring file = mapped;
    Check("its code is a view of base.apk, not a copy",
          queried && info.Type == MEM_MAPPED && named &&
              file.size() >= 9 && file.compare(file.size() - 9, 9, L"\\base.apk") == 0,
          "type 0x" + std::to_string(info.Type));
  } else {
    std::printf("apk-zip: SKIP view check: gesher-base maps no file views here (no placeholders)\n");
  }

  struct Failing {
    const char* what;
    std::string path;
  };
  const std::string long_entry = "assets/" + std::string(500, 'x') + "/libapkzip.so";
  const std::string long_apk = dir + "/long.apk";
  method = 0xffff;
  Check("long.apk stores its long-named library at a 4096-aligned offset",
        WriteApk(long_apk, long_entry, library, Store::kAligned) &&
            EntryLayout(long_apk, long_entry, &method, &offset) && method == kCompressStored &&
            offset % 4096 == 0 && (long_apk + "!/" + long_entry).size() >= 512);
  // The limit itself: a path of 511 bytes still loads (bionic's 512-byte
  // buffer holds it and its NUL).
  const std::string near_apk = dir + "/near.apk";
  const size_t fixed = near_apk.size() + std::strlen("!/assets//libapkzip.so");
  if (fixed < 511) {
    const std::string near_entry = "assets/" + std::string(511 - fixed, 'y') + "/libapkzip.so";
    const std::string near_path = near_apk + "!/" + near_entry;
    void* near_handle = WriteApk(near_apk, near_entry, library, Store::kAligned)
                     ? dlopen(near_path.c_str(), RTLD_NOW) : nullptr;
    e = Error();
    Check("a path of 511 bytes loads", near_path.size() == 511 && near_handle != nullptr, e);
  }
  const Failing failing[] = {
      {"a missing entry", good + "!/assets/lspatch/so/x86_64/libmissing.so"},
      {"a DEFLATED entry", deflated + "!/" + entry},
      {"a misaligned STORED entry", misaligned + "!/" + entry},
      {"a missing APK", dir + "/missing.apk!/" + entry},
      {"a stored, aligned entry whose path is 512 bytes or more", long_apk + "!/" + long_entry},
  };
  for (const Failing& f : failing) {
    void* h = dlopen(f.path.c_str(), RTLD_NOW);
    e = Error();
    Check(std::string(f.what) + " is \"library ... not found\"",
          h == nullptr && e == NotFound(f.path), e);
  }

  // RTLD_NOLOAD: only a library already loaded.
  const std::string unloaded_apk = dir + "/unloaded.apk";
  const std::string unloaded = unloaded_apk + "!/" + entry;
  Check("unloaded.apk is written", WriteApk(unloaded_apk, entry, library, Store::kAligned));
  Check("dlopen(RTLD_NOLOAD) of the loaded APK library returns its handle",
        dlopen(path.c_str(), RTLD_NOW | RTLD_NOLOAD) == handle, Error());
  void* h = dlopen(unloaded.c_str(), RTLD_NOW | RTLD_NOLOAD);
  e = Error();
  Check("dlopen(RTLD_NOLOAD) of a stored library not loaded fails with bionic's text",
        h == nullptr && e == NotLoaded(unloaded), e);
  h = dlopen(failing[0].path.c_str(), RTLD_NOW | RTLD_NOLOAD);
  e = Error();
  Check("dlopen(RTLD_NOLOAD) of a missing entry is \"library ... not found\"",
        h == nullptr && e == NotFound(failing[0].path), e);

  // --- through the bionic shim's dlopen (the app library's own) -------------
  auto guest_dlopen = reinterpret_cast<void* (SYSV*)(const char*)>(dlsym(handle, "apk_zip_dlopen"));
  auto guest_dlerror = reinterpret_cast<const char* (SYSV*)()>(dlsym(handle, "apk_zip_dlerror"));
  Check("the guest dlopen/dlerror exports exist", guest_dlopen != nullptr && guest_dlerror != nullptr);
  if (guest_dlopen != nullptr && guest_dlerror != nullptr) {
    Check("the bionic shim's dlopen of the same path returns the same handle",
          guest_dlopen(path.c_str()) == handle);
    for (const Failing& f : failing) {
      void* h = guest_dlopen(f.path.c_str());
      const char* text = guest_dlerror();
      const std::string got = text != nullptr ? text : "";
      Check(std::string("the bionic shim's dlopen: ") + f.what + " is \"library ... not found\"",
            h == nullptr && got == NotFound(f.path), got);
    }
  }
  auto guest_dlopen_flags =
      reinterpret_cast<void* (SYSV*)(const char*, int)>(dlsym(handle, "apk_zip_dlopen_flags"));
  auto guest_dlopen_ext =
      reinterpret_cast<void* (SYSV*)(const char*, int, uint64_t)>(
          dlsym(handle, "apk_zip_dlopen_ext"));
  Check("the guest dlopen(flags)/android_dlopen_ext exports exist",
        guest_dlopen_flags != nullptr && guest_dlopen_ext != nullptr && guest_dlerror != nullptr);
  if (guest_dlopen_flags != nullptr && guest_dlopen_ext != nullptr && guest_dlerror != nullptr) {
    constexpr int kBionicRtldNow = 2, kBionicRtldNoload = 4;
    constexpr uint64_t kDlextForceLoad = 0x40;
    auto guest_error = [&] {
      const char* text = guest_dlerror();
      return std::string(text != nullptr ? text : "");
    };
    Check("the bionic shim's dlopen(RTLD_NOLOAD) of the loaded library returns its handle",
          guest_dlopen_flags(path.c_str(), kBionicRtldNow | kBionicRtldNoload) == handle);
    void* g = guest_dlopen_flags(unloaded.c_str(), kBionicRtldNow | kBionicRtldNoload);
    std::string got = guest_error();
    Check("the bionic shim's dlopen(RTLD_NOLOAD) of one not loaded fails with bionic's text",
          g == nullptr && got == NotLoaded(unloaded), got);
    g = guest_dlopen_ext(path.c_str(), kBionicRtldNow, kDlextForceLoad);
    got = guest_error();
    Check("android_dlopen_ext(FORCE_LOAD) of the loaded APK library fails, not returning it",
          g == nullptr &&
              got == "dlopen failed: android_dlopen_ext: extended flags 0x40 are not supported",
          got);
    g = guest_dlopen_ext(path.c_str(), kBionicRtldNow | kBionicRtldNoload, kDlextForceLoad);
    got = guest_error();
    Check("android_dlopen_ext(FORCE_LOAD, RTLD_NOLOAD) of the loaded library fails as on bionic",
          g == nullptr && got == NotLoaded(path), got);
    g = guest_dlopen_ext(unloaded.c_str(), kBionicRtldNow, kDlextForceLoad);
    got = g == nullptr ? guest_error() : std::string();
    Check("android_dlopen_ext(FORCE_LOAD) of one not loaded loads it",
          g != nullptr && g != handle && guest_dlopen_flags(unloaded.c_str(), kBionicRtldNow) == g,
          got);
  }

  // --- the same base name from a directory is another library ---------------
  const std::string extracted_dir = dir + "/lib";
  CreateDirectoryA(extracted_dir.c_str(), nullptr);
  const std::string extracted = extracted_dir + "/libapkzip.so";
  FILE* out = std::fopen(extracted.c_str(), "wb");
  const bool written = out != nullptr &&
                       std::fwrite(library.data(), 1, library.size(), out) == library.size();
  if (out != nullptr) std::fclose(out);
  void* file_handle = written ? dlopen(extracted.c_str(), RTLD_NOW) : nullptr;
  e = Error();
  Check("an extracted libapkzip.so loads as a library of its own",
        file_handle != nullptr && file_handle != handle, e);
  if (file_handle != nullptr) {
    auto file_name = reinterpret_cast<const char* (SYSV*)()>(dlsym(file_handle, "apk_zip_dladdr_name"));
    name = file_name != nullptr ? file_name() : nullptr;
    Check("the extracted library names its own file",
          name != nullptr && EndsWith(name, "/lib/libapkzip.so"), name != nullptr ? name : "(null)");
  }
  Check("the APK path still returns the APK's library", dlopen(path.c_str(), RTLD_NOW) == handle);

  RemoveTree(dir);
  std::printf("apk-zip: %d checks, %d failures\n", checks, failures);
  if (failures == 0) std::printf("apk_zip_dlopen_test all passed\n");
  return failures == 0 ? 0 : 1;
}
