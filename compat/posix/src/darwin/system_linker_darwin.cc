// gesher-base: Gesher's arm64 ELF loader as /system/bin/linker64
// (system_linker.h, docs/decisions/0096-elf-loader-as-system-linker64.md).
// The design matches system_linker.cc; the image names EM_AARCH64, the
// loader Gesher runs natively on Apple silicon.
#include "../system_linker.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "../internal.h"
#include "host_libc.h"

namespace gesher::system_linker {
namespace {

constexpr char kNoteName[] = "Gesher";
constexpr char kNoteText[] =
    "Gesher ELF loader: the dynamic linker of this process, part of Gesher's runtime. "
    "It loads arm64 ELF natively. Not a program: exec of /system/bin/linker64 runs the "
    "program named after it.";
constexpr char kComment[] = "Gesher ELF loader";
constexpr uint32_t kNoteType = 1;

void Put16(std::string* out, size_t offset, uint16_t v) {
  for (int i = 0; i < 2; ++i) (*out)[offset + i] = static_cast<char>(v >> (8 * i));
}
void Put32(std::string* out, size_t offset, uint32_t v) {
  for (int i = 0; i < 4; ++i) (*out)[offset + i] = static_cast<char>(v >> (8 * i));
}
void Put64(std::string* out, size_t offset, uint64_t v) {
  for (int i = 0; i < 8; ++i) (*out)[offset + i] = static_cast<char>(v >> (8 * i));
}
size_t Align(std::string* out, size_t align) {
  while (out->size() % align != 0) out->push_back('\0');
  return out->size();
}

std::string BuildImage() {
  constexpr size_t kEhdr = 64, kPhdr = 56, kShdr = 64;
  constexpr int kPhnum = 3, kShnum = 4;
  std::string out(kEhdr + kPhnum * kPhdr, '\0');

  const size_t note = Align(&out, 4);
  out.append(12, '\0');
  Put32(&out, note, sizeof(kNoteName));
  Put32(&out, note + 4, sizeof(kNoteText));
  Put32(&out, note + 8, kNoteType);
  out.append(kNoteName, sizeof(kNoteName));
  Align(&out, 4);
  out.append(kNoteText, sizeof(kNoteText));
  Align(&out, 4);
  const size_t note_size = out.size() - note;

  const size_t comment = out.size();
  out.append(kComment, sizeof(kComment));

  constexpr char kShstr[] = "\0.note.gesher\0.comment\0.shstrtab";
  const size_t shstrtab = out.size();
  out.append(kShstr, sizeof(kShstr));
  const size_t shoff = Align(&out, 8);
  out.append(kShnum * kShdr, '\0');
  const size_t size = out.size();

  // ELF header: ELF64, little-endian, ET_DYN, EM_AARCH64, no entry point.
  std::memcpy(out.data(), "\x7f" "ELF", 4);
  out[4] = 2;
  out[5] = 1;
  out[6] = 1;
  Put16(&out, 16, 3);
  Put16(&out, 18, 183);  // EM_AARCH64
  Put32(&out, 20, 1);
  Put64(&out, 24, 0);
  Put64(&out, 32, kEhdr);
  Put64(&out, 40, shoff);
  Put16(&out, 52, kEhdr);
  Put16(&out, 54, kPhdr);
  Put16(&out, 56, kPhnum);
  Put16(&out, 58, kShdr);
  Put16(&out, 60, kShnum);
  Put16(&out, 62, 3);

  auto phdr = [&](int i, uint32_t type, uint32_t flags, uint64_t offset, uint64_t filesz,
                  uint64_t align) {
    const size_t p = kEhdr + i * kPhdr;
    Put32(&out, p, type);
    Put32(&out, p + 4, flags);
    Put64(&out, p + 8, offset);
    Put64(&out, p + 16, offset);
    Put64(&out, p + 24, offset);
    Put64(&out, p + 32, filesz);
    Put64(&out, p + 40, filesz);
    Put64(&out, p + 48, align);
  };
  phdr(0, 1, 4, 0, size, 4096);
  phdr(1, 4, 4, note, note_size, 4);
  phdr(2, 0x6474e551, 6, 0, 0, 16);

  auto shdr = [&](int i, uint32_t name, uint32_t type, uint64_t flags, uint64_t offset,
                  uint64_t sh_size, uint64_t align, uint64_t entsize) {
    const size_t s = shoff + i * kShdr;
    Put32(&out, s, name);
    Put32(&out, s + 4, type);
    Put64(&out, s + 8, flags);
    Put64(&out, s + 16, (flags & 2) != 0 ? offset : 0);
    Put64(&out, s + 24, offset);
    Put64(&out, s + 32, sh_size);
    Put64(&out, s + 48, align);
    Put64(&out, s + 56, entsize);
  };
  shdr(1, 1, 7, 2, note, note_size, 4, 0);
  shdr(2, 14, 1, 0x30, comment, sizeof(kComment), 1, 1);
  shdr(3, 23, 3, 0, shstrtab, sizeof(kShstr), 1, 0);
  return out;
}

std::string Environment(const char* name) {
  const char* value = getenv(name);
  return value != nullptr ? value : "";
}

std::string DataDirectory() {
  std::string data = Environment("ANDROID_DATA");
  if (!data.empty()) {
    HostPath mapped;
    if (MapPath(data.c_str(), &mapped) != PathKind::kFile) return {};
    return mapped;
  }
  std::string home = Environment("HOME");
  if (!home.empty()) return home + "/Library/Application Support/Gesher/data";
  std::string tmp = Environment("TMPDIR");
  if (!tmp.empty()) return tmp + "/Gesher/data";
  return {};
}

void MakeDirectories(const std::string& dir) {
  using MkdirFn = int (*)(const char*, mode_t);
  static MkdirFn mkdir_fn = host::Resolve<MkdirFn>("mkdir");
  for (size_t i = 1; i <= dir.size(); ++i) {
    if (i == dir.size() || dir[i] == '/') {
      std::string part = dir.substr(0, i);
      if (!part.empty()) mkdir_fn(part.c_str(), 0755);
    }
  }
}

bool ReadAll(const std::string& path, std::string* out) {
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  using ReadFn = ssize_t (*)(int, void*, size_t);
  static ReadFn read_fn = host::Resolve<ReadFn>("read");
  int fd = open_fn(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  struct stat st;
  bool ok = host::fstat()(fd, &st) == 0 && st.st_size >= 0 && st.st_size <= 65536;
  if (ok) {
    out->assign(static_cast<size_t>(st.st_size), '\0');
    size_t total = 0;
    while (ok && total < out->size()) {
      ssize_t n = read_fn(fd, out->data() + total, out->size() - total);
      if (n <= 0) ok = false;
      else total += static_cast<size_t>(n);
    }
  }
  host::close()(fd);
  return ok;
}

bool Place(const std::string& path, const std::string& image) {
  std::string existing;
  if (ReadAll(path, &existing) && existing == image) return true;
  const std::string temp = path + "." + std::to_string(getpid()) + ".tmp";
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  using WriteFn = ssize_t (*)(int, const void*, size_t);
  static WriteFn write_fn = host::Resolve<WriteFn>("write");
  using RenameFn = int (*)(const char*, const char*);
  static RenameFn rename_fn = host::Resolve<RenameFn>("rename");
  using UnlinkFn = int (*)(const char*);
  static UnlinkFn unlink_fn = host::Resolve<UnlinkFn>("unlink");
  int fd = open_fn(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return false;
  size_t total = 0;
  bool ok = true;
  while (ok && total < image.size()) {
    ssize_t n = write_fn(fd, image.data() + total, image.size() - total);
    if (n <= 0) ok = false;
    else total += static_cast<size_t>(n);
  }
  host::close()(fd);
  if (ok && rename_fn(temp.c_str(), path.c_str()) == 0) return true;
  if (ReadAll(path, &existing) && existing == image) {
    unlink_fn(temp.c_str());
    return true;
  }
  unlink_fn(temp.c_str());
  return false;
}

bool IsHexName(const char* name) {
  size_t n = 0;
  for (; name[n] != '\0'; ++n) {
    if (!((name[n] >= '0' && name[n] <= '9') || (name[n] >= 'a' && name[n] <= 'f'))) return false;
  }
  return n == 8;
}

void MarkUsed(const std::string& dir) {
  using UtimensatFn = int (*)(int, const char*, const struct timespec*, int);
  static UtimensatFn utimensat_fn = host::Resolve<UtimensatFn>("utimensat");
  utimensat_fn(AT_FDCWD, dir.c_str(), nullptr, 0);
}

bool ProcessRuns(pid_t pid) {
  using KillFn = int (*)(pid_t, int);
  static KillFn kill_fn = host::Resolve<KillFn>("kill");
  if (kill_fn(pid, 0) == 0) return true;
  return errno == EPERM;
}

void Prune(const std::string& root, const std::string& keep) {
  constexpr int64_t kWeek = 7LL * 24 * 3600;
  struct timespec now_ts;
  clock_gettime(CLOCK_REALTIME, &now_ts);
  int64_t now = now_ts.tv_sec;
  using OpendirFn = DIR* (*)(const char*);
  static OpendirFn opendir_fn = host::Resolve<OpendirFn>("opendir");
  using ReaddirFn = struct dirent* (*)(DIR*);
  static ReaddirFn readdir_fn = host::Resolve<ReaddirFn>("readdir");
  using ClosedirFn = int (*)(DIR*);
  static ClosedirFn closedir_fn = host::Resolve<ClosedirFn>("closedir");
  using UnlinkFn = int (*)(const char*);
  static UnlinkFn unlink_fn = host::Resolve<UnlinkFn>("unlink");
  using RmdirFn = int (*)(const char*);
  static RmdirFn rmdir_fn = host::Resolve<RmdirFn>("rmdir");
  DIR* dir = opendir_fn(root.c_str());
  if (dir == nullptr) return;
  while (struct dirent* entry = readdir_fn(dir)) {
    if (!IsHexName(entry->d_name)) continue;
    const std::string sub = root + "/" + entry->d_name;
    struct stat st;
    if (host::stat()(sub.c_str(), &st) < 0 || !S_ISDIR(st.st_mode)) continue;
    if (keep == entry->d_name) {
      DIR* temps = opendir_fn(sub.c_str());
      if (temps == nullptr) continue;
      while (struct dirent* temp = readdir_fn(temps)) {
        std::string name = temp->d_name;
        if (name.rfind("linker64.", 0) == 0 && name.size() > 13 &&
            name.substr(name.size() - 4) == ".tmp") {
          pid_t pid = static_cast<pid_t>(strtol(name.c_str() + 9, nullptr, 10));
          if (!ProcessRuns(pid)) unlink_fn((sub + "/" + name).c_str());
        }
      }
      closedir_fn(temps);
      continue;
    }
    int64_t written = st.st_mtim.tv_sec;
    if (now < written || now - written < kWeek) continue;
    DIR* files = opendir_fn(sub.c_str());
    if (files != nullptr) {
      while (struct dirent* file = readdir_fn(files)) {
        if (file->d_name[0] == '.' && file->d_name[1] == '\0') continue;
        if (file->d_name[0] == '.' && file->d_name[1] == '.' && file->d_name[2] == '\0') continue;
        unlink_fn((sub + "/" + file->d_name).c_str());
      }
      closedir_fn(files);
    }
    rmdir_fn(sub.c_str());
  }
  closedir_fn(dir);
}

std::string FinalPath(const std::string& path) {
  using RealpathFn = char* (*)(const char*, char*);
  static RealpathFn realpath_fn = host::Resolve<RealpathFn>("realpath");
  char resolved[PATH_MAX];
  if (realpath_fn(path.c_str(), resolved) == nullptr) return {};
  return resolved;
}

std::mutex g_file_mutex;
std::atomic<bool> g_file_ready{false};
std::mutex g_mapped_mutex;
std::atomic<bool> g_mapped{false};
std::string g_file;
int g_held_fd = -1;

std::string HashName() {
  const std::string image = BuildImage();
  uint32_t fnv = 2166136261u;
  for (unsigned char c : image) fnv = (fnv ^ c) * 16777619u;
  char name[16];
  std::snprintf(name, sizeof(name), "%08x", fnv);
  return name;
}

struct Identity {
  bool known = false;
  std::string path;
  int64_t dev = 0;
  uint64_t ino = 0;
};

std::mutex g_identity_mutex;
bool g_identity_probed = false;
Identity g_identity;

void LearnLocked(const std::string& path) {
  struct stat st;
  if (host::stat()(path.c_str(), &st) < 0) return;
  g_identity.known = true;
  g_identity.dev = static_cast<int64_t>(st.st_dev);
  g_identity.ino = static_cast<uint64_t>(st.st_ino);
  g_identity.path = FinalPath(path);
}

template <typename F>
bool WithIdentity(F f, bool reprobe = false) {
  std::lock_guard<std::mutex> lock(g_identity_mutex);
  if (!g_identity.known && (!g_identity_probed || reprobe)) {
    g_identity_probed = true;
    if (g_file_ready.load(std::memory_order_acquire)) {
      if (!g_file.empty()) LearnLocked(g_file);
    } else {
      const std::string data = DataDirectory();
      if (!data.empty()) {
        LearnLocked(data + "/system/gesher-linker/" + HashName() + "/linker64");
      }
    }
  }
  return g_identity.known && f(g_identity);
}

}  // namespace

std::string Image() {
  static const std::string image = BuildImage();
  return image;
}

const std::string& File() {
  if (g_file_ready.load(std::memory_order_acquire)) return g_file;
  std::lock_guard<std::mutex> once(g_file_mutex);
  if (g_file_ready.load(std::memory_order_relaxed)) return g_file;
  [] {
    const std::string data = DataDirectory();
    if (!data.empty()) {
      const std::string image = Image();
      const std::string name = HashName();
      const std::string root = data + "/system/gesher-linker";
      const std::string dir = root + "/" + name;
      MakeDirectories(dir);
      MarkUsed(dir);
      const std::string path = dir + "/linker64";
      if (Place(path, image)) {
        g_file = FinalPath(path);
        // Held for the process's life: the name refuses changes, and the
        // open descriptor keeps the inode alive for identity checks.
        using OpenFn = int (*)(const char*, int, ...);
        static OpenFn open_fn = host::Resolve<OpenFn>("open");
        g_held_fd = open_fn(path.c_str(), O_RDONLY);
        std::lock_guard<std::mutex> lock(g_identity_mutex);
        g_identity = Identity();
        g_identity_probed = true;
        if (!g_file.empty()) LearnLocked(g_file);
      }
      Prune(root, name);
    }
  }();
  g_file_ready.store(true, std::memory_order_release);
  return g_file;
}

bool IsName(const char* path) {
  if (path == nullptr || path[0] != '/' || path[1] == '/') return false;
  const size_t length = std::strlen(path);
  if (length == 0 || path[length - 1] == '/') return false;
  static constexpr std::string_view kParts[] = {"system", "bin", "linker64"};
  size_t count = 0;
  std::string_view rest(path);
  while (!rest.empty()) {
    const size_t slash = rest.find('/');
    const std::string_view part = rest.substr(0, slash);
    rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
    if (part.empty()) continue;
    if (count == 3) return false;
    if (part == ".") continue;
    if (part == "..") {
      if (count > 0) --count;
      continue;
    }
    if (part != kParts[count]) return false;
    ++count;
  }
  return count == 3;
}

int RefuseChange(const char* path) {
  if (!IsName(path)) return 0;
  errno = EROFS;
  return -1;
}

bool IsFile(const std::string& host_path) {
  return WithIdentity([&](const Identity& id) {
    return !id.path.empty() && host_path == id.path;
  });
}

bool IsFileHandle(int fd, bool reprobe) {
  struct stat st;
  if (host::fstat()(fd, &st) < 0 || !S_ISREG(st.st_mode)) return false;
  if (!WithIdentity([](const Identity&) { return true; }, reprobe)) return false;
  return WithIdentity([&](const Identity& known) {
    return known.dev == static_cast<int64_t>(st.st_dev) &&
           known.ino == static_cast<uint64_t>(st.st_ino);
  });
}

bool IsFilePath(const std::string& host_path, bool follow, bool reprobe) {
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  int fd = open_fn(host_path.c_str(), O_RDONLY | (follow ? 0 : 0x200000 /* O_SYMLINK */));
  if (fd < 0) return false;
  const bool is = IsFileHandle(fd, reprobe);
  host::close()(fd);
  return is;
}

int RefuseChangeHandle(int fd) {
  if (!IsFileHandle(fd)) return 0;
  errno = EROFS;
  return -1;
}

void EnsureMapped() {
  if (g_mapped.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> once(g_mapped_mutex);
  if (g_mapped.load(std::memory_order_relaxed)) return;
  [] {
    const std::string& file = File();
    if (file.empty()) return;
    using OpenFn = int (*)(const char*, int, ...);
    static OpenFn open_fn = host::Resolve<OpenFn>("open");
    int fd = open_fn(file.c_str(), O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (host::fstat()(fd, &st) < 0 || st.st_size <= 0) {
      host::close()(fd);
      return;
    }
    void* view = host::mmap()(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    host::close()(fd);
    if (view == MAP_FAILED) return;
    const std::string image = Image();
    if (static_cast<size_t>(st.st_size) < image.size() ||
        std::memcmp(view, image.data(), image.size()) != 0) {
      host::munmap()(view, static_cast<size_t>(st.st_size));
    }
  }();
  g_mapped.store(true, std::memory_order_release);
}

void LinkerForkLock() {
  g_identity_mutex.lock();
  g_file_mutex.lock();
  g_mapped_mutex.lock();
}
void LinkerForkUnlock() {
  g_mapped_mutex.unlock();
  g_file_mutex.unlock();
  g_identity_mutex.unlock();
}

}  // namespace gesher::system_linker
