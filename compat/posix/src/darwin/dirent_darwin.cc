// gesher-base: directory reading on Darwin. Host DIR streams serve real
// directories (entries translated to the Linux dirent layout); virtual
// directories are snapshots from procfs::List. getdents64 packs
// linux_dirent64 records from the fd's stream, kept on the description.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <vector>

#include <gesher/procfs_fd.h>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

// Darwin's struct dirent (sys/dirent.h), for reading host readdir results.
struct HostDirent {
  uint64_t d_ino;
  uint64_t d_seekoff;
  uint16_t d_reclen;
  uint16_t d_namlen;
  uint8_t d_type;
  char d_name[1024];
};

struct DirStream {
  void* host_dir = nullptr;              // host DIR*, real directories
  std::vector<procfs::Entry> snapshot;   // virtual directories
  size_t index = 0;
  bool virtual_dir = false;
  bool has_peek = false;
  struct dirent peek;
  ~DirStream() {
    if (host_dir) host::closedir()(host_dir);
  }
};

void FillEntry(const HostDirent& host, long index, struct dirent* out) {
  memset(out, 0, sizeof(*out));
  out->d_ino = host.d_ino;
  out->d_off = index + 1;
  out->d_reclen = sizeof(*out);
  out->d_type = host.d_type;
  size_t n = host.d_namlen < sizeof(out->d_name) - 1 ? host.d_namlen : sizeof(out->d_name) - 1;
  memcpy(out->d_name, host.d_name, n);
  out->d_name[n] = '\0';
}

void FillEntry(const procfs::Entry& entry, long index, struct dirent* out) {
  memset(out, 0, sizeof(*out));
  out->d_ino = 1;
  out->d_off = index + 1;
  out->d_reclen = sizeof(*out);
  out->d_type = entry.type;
  size_t n = entry.name.size() < sizeof(out->d_name) - 1 ? entry.name.size()
                                                          : sizeof(out->d_name) - 1;
  memcpy(out->d_name, entry.name.data(), n);
  out->d_name[n] = '\0';
}

// Reads the next entry into `out`. False at the end (errno 0) or on error
// (errno set).
bool NextEntry(DirStream& stream, struct dirent* out) {
  if (stream.has_peek) {
    *out = stream.peek;
    stream.has_peek = false;
    return true;
  }
  if (stream.virtual_dir) {
    if (stream.index >= stream.snapshot.size()) return false;
    FillEntry(stream.snapshot[stream.index], static_cast<long>(stream.index), out);
    ++stream.index;
    return true;
  }
  errno = 0;
  void* host_entry = host::readdir()(stream.host_dir);
  if (host_entry == nullptr) {
    if (errno != 0) errno = ErrnoFromHost(static_cast<unsigned long>(errno));
    return false;
  }
  FillEntry(*static_cast<const HostDirent*>(host_entry), static_cast<long>(stream.index), out);
  ++stream.index;
  return true;
}

bool PeekEntry(DirStream& stream, struct dirent* out) {
  if (!stream.has_peek) {
    if (!NextEntry(stream, &stream.peek)) return false;
    stream.has_peek = true;
  }
  *out = stream.peek;
  return true;
}

// The fd's directory stream, created on first use. Nullptr with errno set.
std::shared_ptr<DirStream> StreamFor(int fd) {
  std::shared_ptr<OpenFileDescription> ofd;
  if (!LookupOfd(fd, &ofd)) {
    // An fd gesher-base has not seen: register it so the stream has a home.
    int flags = GetFileStatusFlags(fd);
    if (flags < 0) return nullptr;
    RegisterOfd(fd, flags);
    LookupOfd(fd, &ofd);
  }
  std::lock_guard<std::mutex> lock(ofd->mutex);
  if (ofd->directory_stream) {
    return std::static_pointer_cast<DirStream>(ofd->directory_stream);
  }
  auto stream = std::make_shared<DirStream>();
  unsigned type = 0;
  std::string linux_path;
  if (procfs::DescribeHandle(fd, &type, &linux_path)) {
    HostPath name = linux_path.substr(1);  // strip leading '/'
    if (!procfs::List(name, &stream->snapshot)) return nullptr;
    stream->virtual_dir = true;
  } else {
    int dup_fd = host::dup()(fd);
    if (dup_fd < 0) {
      FailWithLastError();
      return nullptr;
    }
    stream->host_dir = host::fdopendir()(dup_fd);
    if (stream->host_dir == nullptr) {
      host::close()(dup_fd);
      FailWithLastError();
      return nullptr;
    }
  }
  ofd->directory_stream = stream;
  return stream;
}

struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

}  // namespace

// Rewinds fd's directory stream (lseek to 0). False when fd has no stream.
bool DirentRewind(int fd) {
  std::shared_ptr<OpenFileDescription> ofd;
  if (!LookupOfd(fd, &ofd) || !ofd->directory_stream) return false;
  auto stream = std::static_pointer_cast<DirStream>(ofd->directory_stream);
  std::lock_guard<std::mutex> lock(ofd->mutex);
  stream->index = 0;
  stream->has_peek = false;
  if (stream->host_dir) host::rewinddir()(stream->host_dir);
  return true;
}

}  // namespace gesher

struct gesher_DIR {
  int fd = -1;
  std::shared_ptr<gesher::DirStream> stream;
  struct dirent entry;
  bool owns_fd = true;
};

extern "C" {

DIR* opendir(const char* name) {
  gesher::HostPath host;
  gesher::PathKind kind = gesher::MapPath(name, &host);
  if (kind == gesher::PathKind::kMissing || kind == gesher::PathKind::kBinder) {
    errno = ENOENT;
    return nullptr;
  }
  int fd;
  if (kind == gesher::PathKind::kVirtual) {
    fd = gesher::procfs::Open(host, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return nullptr;
  } else {
    fd = open(name, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return nullptr;
  }
  DIR* dir = fdopendir(fd);
  if (dir == nullptr) close(fd);
  return dir;
}

DIR* fdopendir(int fd) {
  auto stream = gesher::StreamFor(fd);
  if (!stream) return nullptr;
  auto* dir = new gesher_DIR();
  dir->fd = fd;
  dir->stream = stream;
  return dir;
}

struct dirent* readdir(DIR* dir) {
  struct dirent* result = nullptr;
  if (readdir_r(dir, &dir->entry, &result) != 0) return nullptr;
  return result;
}

int readdir_r(DIR* dir, struct dirent* entry, struct dirent** result) {
  *result = nullptr;
  errno = 0;
  if (!gesher::NextEntry(*dir->stream, entry)) return errno;
  *result = entry;
  return 0;
}

int closedir(DIR* dir) {
  int fd = dir->fd;
  delete dir;
  return close(fd);
}

void rewinddir(DIR* dir) { gesher::DirentRewind(dir->fd); }

long telldir(DIR* dir) { return static_cast<long>(dir->stream->index); }

void seekdir(DIR* dir, long position) {
  if (position <= 0) {
    rewinddir(dir);
    return;
  }
  // Walk forward to the position (positions are entry indices here).
  struct dirent scratch;
  struct dirent* result = nullptr;
  while (static_cast<long>(dir->stream->index) < position) {
    if (readdir_r(dir, &scratch, &result) != 0 || result == nullptr) break;
  }
}

int dirfd(DIR* dir) { return dir->fd; }

ssize_t getdents64(int fd, void* buffer, size_t size) {
  auto stream = gesher::StreamFor(fd);
  if (!stream) return -1;
  char* out = static_cast<char*>(buffer);
  size_t used = 0;
  struct dirent entry;
  while (gesher::PeekEntry(*stream, &entry)) {
    size_t name_len = strlen(entry.d_name) + 1;
    size_t reclen = (offsetof(gesher::linux_dirent64, d_name) + name_len + 7) & ~size_t{7};
    if (used + reclen > size) break;
    gesher::NextEntry(*stream, &entry);
    auto* record = reinterpret_cast<gesher::linux_dirent64*>(out + used);
    record->d_ino = entry.d_ino;
    record->d_off = entry.d_off;
    record->d_reclen = static_cast<unsigned short>(reclen);
    record->d_type = entry.d_type;
    memcpy(record->d_name, entry.d_name, name_len);
    used += reclen;
  }
  if (used == 0) {
    if (errno != 0) return -1;
    // Entries remain but none fit: Linux gives EINVAL.
    if (gesher::PeekEntry(*stream, &entry)) {
      errno = EINVAL;
      return -1;
    }
  }
  return static_cast<ssize_t>(used);
}

}  // extern "C"

namespace gesher {

// Whether fd is open on a /proc (or /sys) file or directory that procfs::Open
// made: its Linux path and whether it is a directory. The bionic shim's
// fstatfs and PathOfFd ask (procfs_fd.h). The registered fd is the handle.
bool ProcfsDescriptor(int fd, std::string* linux_path, bool* directory) {
  unsigned type = 0;
  if (!procfs::DescribeHandle(fd, &type, linux_path)) return false;
  *directory = type == S_IFDIR;
  return true;
}

// Whether path names an existing /proc (or /sys) file, directory or link, as
// statfs sees it, following a link at its end (procfs_fd.h): 1 with its Linux
// path, and for a link *fd or *target; -1 with errno for a link that cannot
// be followed; 0 for a name that is not one of these.
int ProcfsFollow(const char* path, std::string* linux_path, int* fd, std::string* target) {
  HostPath name;
  if (path == nullptr || MapPath(path, &name) != PathKind::kVirtual) return 0;
  const procfs::NameStatus status = procfs::Describe(name);
  if (status.type == 0) return 0;
  *linux_path = procfs::LinuxName(name);
  if (linux_path->rfind("/proc", 0) != 0 && linux_path->rfind("/sys", 0) != 0) return 0;
  *fd = -1;
  target->clear();
  if (status.type == S_IFLNK) {
    if (status.follow_error != 0) return errno = status.follow_error, -1;
    if (status.fd >= 0) {
      *fd = status.fd;
    } else if (!procfs::ReadLink(name, target)) {
      return -1;
    }
  }
  return 1;
}

}  // namespace gesher
