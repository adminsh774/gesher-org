// gesher bionic shim: libraries stored in an APK, opened by a
// "base.apk!/lib/x86_64/libfoo.so" path, as bionic's linker opens them
// (linker.cpp open_library_in_zipfile, android-16.0.0_r4). An app that does
// not extract its native libraries, or code that loads one from its assets
// (LSPatch's System.load of base.apk!/assets/lspatch/so/<abi>/liblspatch.so),
// passes such a path to System.load or dlopen. docs/native-libs.md.
#include "extra_bionic.h"

#include <gesher/elf_loader.h>

#include <ziparchive/zip_archive.h>

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <string>

namespace gesher::bionic {
namespace {

constexpr char kZipFileSeparator[] = "!/";
// bionic's buffer for the path (open_library_in_zipfile): a longer one is ignored.
constexpr size_t kMaxZipLibraryPath = 512;
// bionic requires the entry's offset to be a multiple of the page size.
constexpr uint64_t kPageSize = 4096;

// bionic's normalize_path (linker_utils.cpp): removes "/./", "//" and
// "<dir>/..". The path must be absolute; on Windows a drive ("D:/...") is
// absolute too, and is kept as it is.
bool NormalizePath(const char* path, std::string* normalized) {
  std::string prefix;
  if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
      path[1] == ':' && path[2] == '/') {
    prefix.assign(path, 2);
    path += 2;
  }
  if (path[0] != '/') return false;
  std::string out;
  const char* in = path;
  while (*in != 0) {
    if (*in == '/') {
      const char c1 = in[1];
      if (c1 == '.') {
        const char c2 = in[2];
        if (c2 == '/') {
          in += 2;
          continue;
        } else if (c2 == '.' && (in[3] == '/' || in[3] == 0)) {
          in += 3;
          while (!out.empty()) {
            const char last = out.back();
            out.pop_back();
            if (last == '/') break;
          }
          // At the end, keep the '/' (or write the first one for "/.."):
          // bionic makes "/a/b/.." "/a/", "/a/.." "/".
          if (in[0] == 0) out += '/';
          continue;
        }
      } else if (c1 == '/') {
        ++in;
        continue;
      }
    }
    out += *in++;
  }
  *normalized = prefix + out;
  return true;
}

// Where the library `path` names is stored in its zip, as bionic's
// open_library_in_zipfile finds it: the zip file before the first "!/", the
// entry after it, which must be stored (not compressed) at a page-aligned
// offset. False when it is not so (bionic then opens the path as a file).
struct ZipLibrary {
  int fd = -1;                // the zip, open: what was examined is what is mapped
  std::string reported_path;  // realpath(zip) + "!/" + entry
  uint64_t offset = 0;
  uint64_t size = 0;

  ZipLibrary() = default;
  ZipLibrary(const ZipLibrary&) = delete;
  ZipLibrary& operator=(const ZipLibrary&) = delete;
  ~ZipLibrary() {
    if (fd >= 0) close(fd);
  }
};

bool FindZipLibrary(const char* input_path, ZipLibrary* library) {
  std::string path;
  if (!NormalizePath(input_path, &path)) return false;
  const size_t separator = path.find(kZipFileSeparator);
  if (separator == std::string::npos) return false;
  if (path.size() >= kMaxZipLibraryPath) return false;
  const std::string zip_path = path.substr(0, separator);
  const std::string entry_name = path.substr(separator + 2);
  library->fd = open(zip_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (library->fd < 0) return false;
  ZipArchiveHandle handle = nullptr;
  if (OpenArchiveFd(library->fd, zip_path.c_str(), &handle, /*assume_ownership=*/false) != 0) {
    CloseArchive(handle);  // releases what a failed open allocated
    return false;
  }
  ZipEntry64 entry;
  const bool usable = FindEntry(handle, entry_name, &entry) == 0 &&
                      entry.method == kCompressStored && entry.offset >= 0 &&
                      static_cast<uint64_t>(entry.offset) % kPageSize == 0;
  CloseArchive(handle);
  if (!usable) return false;
  library->offset = static_cast<uint64_t>(entry.offset);
  library->size = entry.uncompressed_length;
  // bionic: the realpath of the zip's descriptor (realpath_fd), then the
  // separator and entry; the path as normalized when there is none.
  const std::string fd_link = "/proc/self/fd/" + std::to_string(library->fd);
  char* resolved = realpath(fd_link.c_str(), nullptr);
  if (resolved == nullptr) resolved = realpath(zip_path.c_str(), nullptr);
  if (resolved != nullptr) {
    library->reported_path = std::string(resolved) + path.substr(separator);
    free(resolved);
  } else {
    library->reported_path = path;
  }
  return true;
}

}  // namespace

bool IsZipLibraryPath(const char* path) {
  return path != nullptr && std::strstr(path, kZipFileSeparator) != nullptr;
}

ZipLibraryResult LoadZipLibrary(const char* path, const gesher::elf::LoadOptions& options,
                                ZipLibraryMode mode, gesher::elf::Library** library,
                                std::string* error) {
  *library = nullptr;
  if (!IsZipLibraryPath(path)) return ZipLibraryResult::kNotHandled;
  ZipLibrary found;
  if (FindZipLibrary(path, &found)) {
    if (mode == ZipLibraryMode::kForceNoLoad) {
      // bionic's load_library: the file is found, but not loaded (with
      // FORCE_LOAD, bionic does not look for a loaded one at all).
      *error = std::string("library \"") + path +
               "\" wasn't loaded and RTLD_NOLOAD prevented it";
      return ZipLibraryResult::kFailed;
    }
    // The library's DT_NEEDED are looked up along `options.search_paths`,
    // never in the zip (whose "directory" is no directory). Whether it was
    // loaded already is decided under the loader's lock with the load itself.
    // A library returned holds a reference that dlclose releases: also one
    // RTLD_NOLOAD finds. FORCE_LOAD of one already loaded returns none.
    gesher::elf::LoadOptions range_options = options;
    range_options.no_load = mode == ZipLibraryMode::kNoLoad;
    range_options.reject_loaded_file = mode == ZipLibraryMode::kForceLoad;
    bool was_loaded = false;
    *library = gesher::elf::LoadFileRange(found.reported_path.c_str(), found.fd, found.offset,
                                          found.size, error, range_options, &was_loaded);
    if (*library != nullptr) return ZipLibraryResult::kLoaded;
    if (range_options.no_load && !was_loaded) {
      *error = std::string("library \"") + path + "\" wasn't loaded and RTLD_NOLOAD prevented it";
    }
    return was_loaded && mode == ZipLibraryMode::kForceLoad ? ZipLibraryResult::kAlreadyLoaded
                                                            : ZipLibraryResult::kFailed;
  }
  // bionic then opens the path itself: a file whose directory's name ends
  // in '!' is an ordinary library.
  struct stat st {};
  if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) return ZipLibraryResult::kNotHandled;
  // What bionic's dlerror() says for every such failure (a missing zip or
  // entry, a compressed or misaligned entry, a path too long), also with
  // RTLD_NOLOAD: no file was found to be loaded or not.
  *error = std::string("library \"") + path + "\" not found";
  return ZipLibraryResult::kFailed;
}

}  // namespace gesher::bionic
