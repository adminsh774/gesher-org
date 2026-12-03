// gesher-base: shared host/guest C stdio on Darwin. FILE tokens are
// libSystem FILE allocations (host fdopen); all stream I/O and
// buffering run here over StreamBuffer, reaching read/write/lseek on
// the descriptor, so OFD status (O_APPEND, record locks) is honored.
// The host flockfile lock is the outer lock, as the CRT lock is on
// Win32. Formatting uses the host vsnprintf (arm64 va_list layout is
// shared); scanning bridges through funopen into the host scanner,
// whose reads come from the stream buffer.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <wchar.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include <gesher/stdio.h>

#include "../internal.h"
#include "../ofd_internal.h"
#include "../stdio_internal.h"
#include "../stdio_stream_buffer.h"
#include "../storage_policy.h"
#include "host_libc.h"

namespace gesher::stdio {
namespace {

using Access = StreamBuffer::Access;

struct State {
  std::recursive_mutex mutex;
  StreamBuffer buffer;
  FILE* stream = nullptr;
  int fd = -1;
  bool live = true;
  std::atomic<bool> line_output{false};
  BionicState bionic;
};
using StatePtr = std::shared_ptr<State>;

struct Registry {
  std::mutex mutex;
  std::map<FILE*, StatePtr> streams;
};

Registry* GetRegistry() {
  static Registry* registry = [] {
    auto* created = new Registry();
    std::atexit([] {
      // Flush all live streams at exit.
      Registry* reg = GetRegistry();
      std::vector<StatePtr> states;
      {
        std::lock_guard<std::mutex> lock(reg->mutex);
        for (auto& entry : reg->streams) states.push_back(entry.second);
      }
      for (auto& state : states) {
        std::lock_guard<std::recursive_mutex> lock(state->mutex);
        if (state->live) {
          state->buffer.FlushOutput(
              [fd = state->fd](const char* bytes, unsigned count) {
                return ::write(fd, bytes, count);
              });
        }
      }
    });
    return created;
  }();
  return registry;
}

using FlockfileFn = void (*)(FILE*);
using FtrylockfileFn = int (*)(FILE*);
using FilenoFn = int (*)(FILE*);
using FdopenFn = FILE* (*)(int, const char*);
using FcloseFn = int (*)(FILE*);
using FreopenFn = FILE* (*)(const char*, const char*, FILE*);

FlockfileFn HostFlockfile() {
  static FlockfileFn fn = host::Resolve<FlockfileFn>("flockfile");
  return fn;
}
FlockfileFn HostFunlockfile() {
  static FlockfileFn fn = host::Resolve<FlockfileFn>("funlockfile");
  return fn;
}
int HostFileno(FILE* stream) {
  static FilenoFn fn = host::Resolve<FilenoFn>("fileno");
  return fn(stream);
}

auto Writer(int fd) {
  return [fd](const char* bytes, unsigned count) { return ::write(fd, bytes, count); };
}
auto Seeker(int fd) {
  return [fd](int64_t offset, int whence) {
    return static_cast<int64_t>(::lseek(fd, static_cast<off_t>(offset), whence));
  };
}

int WalkFlush(bool line_only, State* skip = nullptr);

auto Reader(State* state) {
  return [state](char* bytes, unsigned count) {
    if (state->buffer.Buffering() != StreamBuffer::Mode::kFull) WalkFlush(true, state);
    return ::read(state->fd, bytes, count);
  };
}

Access StreamAccess(int flags) {
  return (flags & O_ACCMODE) == O_RDONLY ? Access::kRead
         : (flags & O_ACCMODE) == O_WRONLY ? Access::kWrite
                                           : Access::kUpdate;
}

int ConfigureDefaults(State& state, FILE* stream, int fd, int flags, bool standard = false) {
  state.buffer = StreamBuffer(StreamAccess(flags));
  state.stream = stream;
  state.fd = fd;
  state.live = true;
  state.line_output.store(false, std::memory_order_relaxed);
  state.bionic = {};
  const int saved = errno;
  auto writer = Writer(fd);
  static FILE* host_stderr = [] {
    auto* symbol = host::Resolve<FILE**>("__stderrp");
    return symbol != nullptr ? *symbol : nullptr;
  }();
  if (standard && stream == host_stderr) {
    if (state.buffer.Configure(StreamBuffer::Mode::kNone, nullptr, 0, writer) < 0) return -1;
  } else if (isatty(fd)) {
    if (state.buffer.Configure(StreamBuffer::Mode::kLine, nullptr,
                               OutputBuffer::kDefaultCapacity, writer) < 0) return -1;
  }
  errno = saved;
  return 0;
}

StatePtr Find(FILE* stream, bool create) {
  if (stream == nullptr) return {};
  Registry* registry = GetRegistry();
  {
    std::lock_guard<std::mutex> lock(registry->mutex);
    auto found = registry->streams.find(stream);
    if (found != registry->streams.end()) return found->second;
  }
  if (!create) return {};
  int fd = HostFileno(stream);
  if (fd < 0) return {};
  int flags = GetFileStatusFlags(fd);
  if (flags < 0) return {};
  auto candidate = std::make_shared<State>();
  if (ConfigureDefaults(*candidate, stream, fd, flags, true) < 0) return {};
  std::lock_guard<std::mutex> lock(registry->mutex);
  return registry->streams.emplace(stream, candidate).first->second;
}

class AccessStream {
 public:
  AccessStream(FILE* stream, bool unlocked, bool create = true)
      : locked_stream_(unlocked ? nullptr : stream), cleanup_(Release, this) {
    if (locked_stream_) HostFlockfile()(locked_stream_);
    state_ = Find(stream, create);
    if (state_ && !unlocked) lock_ = std::unique_lock<std::recursive_mutex>(state_->mutex);
    live_ = state_ && state_->live;
    if (state_ && !live_) errno = EBADF;
  }
  explicit operator bool() const { return live_; }
  State* Get() const { return state_.get(); }
  State* operator->() const { return state_.get(); }

 private:
  static void Release(void* raw) {
    auto& access = *static_cast<AccessStream*>(raw);
    if (access.live_) {
      access.state_->line_output.store(
          access.state_->buffer.Writing() &&
              access.state_->buffer.Buffering() == StreamBuffer::Mode::kLine,
          std::memory_order_release);
    }
    access.live_ = false;
    if (access.lock_.owns_lock()) access.lock_.unlock();
    access.state_.reset();
    if (access.locked_stream_) HostFunlockfile()(access.locked_stream_);
    access.locked_stream_ = nullptr;
  }
  StatePtr state_;
  FILE* locked_stream_ = nullptr;
  std::unique_lock<std::recursive_mutex> lock_;
  bool live_ = false;
  CancellationCleanup cleanup_;
};

int WalkFlush(bool line_only, State* skip) {
  Registry* registry = GetRegistry();
  std::vector<StatePtr> streams;
  {
    std::lock_guard<std::mutex> lock(registry->mutex);
    streams.reserve(registry->streams.size());
    for (const auto& entry : registry->streams) streams.push_back(entry.second);
  }
  int result = 0;
  for (const auto& state : streams) {
    if (state.get() == skip ||
        (line_only && !state->line_output.load(std::memory_order_acquire))) continue;
    HostFlockfile()(state->stream);
    std::unique_lock<std::recursive_mutex> lock(state->mutex);
    if (state->live &&
        (!line_only || (state->buffer.Writing() &&
                        state->buffer.Buffering() == StreamBuffer::Mode::kLine)) &&
        state->buffer.FlushOutput(Writer(state->fd)) < 0) result = EOF;
    lock.unlock();
    HostFunlockfile()(state->stream);
  }
  return result;
}

}  // namespace

StreamGuard::StreamGuard(FILE* stream) : cleanup_([](void* raw) {
  static_cast<StreamGuard*>(raw)->Release();
}, this) {
  if (stream == nullptr) return;
  HostFlockfile()(stream);
  auto state = Find(stream, true);
  if (!state || !state->live) {
    HostFunlockfile()(stream);
    errno = EBADF;
    return;
  }
  state->mutex.lock();
  token_ = state;
}
StreamGuard::~StreamGuard() { Release(); }
void StreamGuard::Release() {
  if (!token_) return;
  auto* state = static_cast<State*>(token_.get());
  state->mutex.unlock();
  HostFunlockfile()(state->stream);
  token_.reset();
}
BionicState* StreamGuard::Metadata() const {
  return token_ ? &static_cast<State*>(token_.get())->bionic : nullptr;
}

void Lock(FILE* stream) { HostFlockfile()(stream); }
void Unlock(FILE* stream) { HostFunlockfile()(stream); }
int TryLock(FILE* stream) {
  static FtrylockfileFn fn = host::Resolve<FtrylockfileFn>("ftrylockfile");
  return fn(stream) == 0 ? 0 : EBUSY;
}

FILE* OpenDescriptor(int fd, const char* mode, int flags) {
  auto state = std::make_shared<State>();
  if (ConfigureDefaults(*state, nullptr, fd, flags) < 0) return nullptr;
  static FdopenFn fdopen_fn = host::Resolve<FdopenFn>("fdopen");
  FILE* stream = fdopen_fn(fd, mode);
  if (stream == nullptr) return nullptr;
  state->stream = stream;
  Registry* registry = GetRegistry();
  std::lock_guard<std::mutex> lock(registry->mutex);
  registry->streams.erase(stream);
  registry->streams.emplace(stream, std::move(state));
  return stream;
}

int Register(FILE* stream, int flags) {
  auto state = Find(stream, true);
  if (!state) return -1;
  std::lock_guard<std::recursive_mutex> lock(state->mutex);
  return ConfigureDefaults(*state, stream, HostFileno(stream), flags);
}

void Forget(FILE* stream) {
  auto state = Find(stream, false);
  if (!state) return;
  state->live = false;
  Registry* registry = GetRegistry();
  std::lock_guard<std::mutex> lock(registry->mutex);
  auto found = registry->streams.find(stream);
  if (found != registry->streams.end() && found->second == state) registry->streams.erase(found);
}

int FlushOutput(FILE* stream) {
  AccessStream state(stream, true, false);
  if (!state) return 0;
  return state->buffer.FlushOutput(Writer(state->fd));
}

int PrepareReopenedStream(FILE* stream, int flags) {
  auto state = Find(stream, false);
  if (!state) return Register(stream, flags);
  std::lock_guard<std::recursive_mutex> lock(state->mutex);
  return ConfigureDefaults(*state, stream, HostFileno(stream), flags);
}

size_t Read(void* bytes, size_t size, size_t count, FILE* stream, bool unlocked) {
  if (size == 0 || count == 0) return 0;
  AccessStream state(stream, unlocked);
  if (!state) return 0;
  state->line_output.store(false, std::memory_order_release);
  return state->buffer.Read(bytes, size, count, Reader(state.Get()), Writer(state->fd));
}

size_t Write(const void* bytes, size_t size, size_t count, FILE* stream, bool unlocked) {
  if (size == 0 || count == 0) return 0;
  AccessStream state(stream, unlocked);
  if (!state) return 0;
  return state->buffer.Write(bytes, size, count, Writer(state->fd));
}

char* ReadLine(char* bytes, int count, FILE* stream, bool unlocked) {
  if (count <= 0) std::abort();
  AccessStream state(stream, unlocked);
  if (!state) return nullptr;
  state->line_output.store(false, std::memory_order_release);
  return state->buffer.ReadLine(bytes, count, Reader(state.Get()), Writer(state->fd));
}

int64_t ReadDelimited(char** bytes, size_t* capacity, int delimiter, FILE* stream,
                      bool unlocked) {
  AccessStream state(stream, unlocked);
  if (!state) return -1;
  state->line_output.store(false, std::memory_order_release);
  auto reallocate = [](void* prior, size_t size) { return std::realloc(prior, size); };
  return state->buffer.ReadDelimited(bytes, capacity, delimiter, Reader(state.Get()),
                                     Writer(state->fd), reallocate);
}

int Get(FILE* stream, bool unlocked) {
  AccessStream state(stream, unlocked);
  if (!state) return EOF;
  state->line_output.store(false, std::memory_order_release);
  return state->buffer.Get(Reader(state.Get()), Writer(state->fd));
}

int Put(int value, FILE* stream, bool unlocked) {
  AccessStream state(stream, unlocked);
  if (!state) return EOF;
  unsigned char byte = static_cast<unsigned char>(value);
  return state->buffer.Write(&byte, 1, 1, Writer(state->fd)) == 1 ? byte : EOF;
}

int Flush(FILE* stream, bool unlocked) {
  if (stream == nullptr) return WalkFlush(false);
  AccessStream state(stream, unlocked);
  return state ? state->buffer.Flush(Writer(state->fd)) : EOF;
}

int Error(FILE* stream, bool unlocked) {
  AccessStream state(stream, unlocked);
  return state && state->buffer.Error() ? 1 : 0;
}

int Eof(FILE* stream, bool unlocked) {
  AccessStream state(stream, unlocked);
  return state && state->buffer.Eof() ? 1 : 0;
}

void Clear(FILE* stream, bool unlocked) {
  AccessStream state(stream, unlocked);
  if (state) state->buffer.Clear();
}

void SetError(FILE* stream, int error) {
  AccessStream state(stream, false);
  if (state) state->buffer.SetError(error);
}

int Orient(FILE* stream, int mode, bool unlocked) {
  AccessStream state(stream, unlocked);
  return state ? state->buffer.Orient(mode) : 0;
}

int64_t Seek(FILE* stream, int64_t offset, int whence) {
  AccessStream state(stream, false);
  if (!state) return -1;
  return state->buffer.Seek(offset, whence, Writer(state->fd), Seeker(state->fd));
}

int64_t Tell(FILE* stream) {
  AccessStream state(stream, false);
  if (!state) return -1;
  return state->buffer.Tell(Writer(state->fd), Seeker(state->fd));
}

void StdioForkLock() { GetRegistry()->mutex.lock(); }
void StdioForkUnlock() { GetRegistry()->mutex.unlock(); }

bool ParseMode(const char* mode, int* flags, char crt_mode[4]) {
  if (mode == nullptr) return false;
  int f;
  switch (mode[0]) {
    case 'r': f = O_RDONLY; break;
    case 'w': f = O_WRONLY | O_CREAT | O_TRUNC; break;
    case 'a': f = O_WRONLY | O_CREAT | O_APPEND; break;
    default: return false;
  }
  bool plus = false;
  for (const char* p = mode + 1; *p != '\0'; ++p) {
    switch (*p) {
      case '+': plus = true; break;
      case 'x': f |= O_EXCL; break;
      case 'e': f |= O_CLOEXEC; break;
      default: break;
    }
  }
  if (plus) f = (f & ~O_ACCMODE) | O_RDWR;
  *flags = f;
  crt_mode[0] = mode[0];
  crt_mode[1] = plus ? '+' : 'b';
  crt_mode[2] = plus ? 'b' : '\0';
  crt_mode[3] = '\0';
  return true;
}

}  // namespace gesher::stdio

namespace {

FILE* StandardStream(int fd) {
  const char* symbol = fd == 0 ? "__stdinp" : fd == 1 ? "__stdoutp" : "__stderrp";
  auto* slot = gesher::host::Resolve<FILE**>(symbol);
  return slot != nullptr ? *slot : nullptr;
}

int FormatToStream(FILE* stream, const char* format, va_list ap) {
  va_list measure;
  va_copy(measure, ap);
  using VsnprintfFn = int (*)(char*, size_t, const char*, va_list);
  static VsnprintfFn vsnprintf_fn = gesher::host::Resolve<VsnprintfFn>("vsnprintf");
  int needed = vsnprintf_fn(nullptr, 0, format, measure);
  va_end(measure);
  if (needed < 0) return -1;
  std::string buffer(static_cast<size_t>(needed) + 1, '\0');
  int written = vsnprintf_fn(buffer.data(), buffer.size(), format, ap);
  if (written < 0) return -1;
  size_t out = gesher::stdio::Write(buffer.data(), 1, static_cast<size_t>(written), stream);
  return out == static_cast<size_t>(written) ? written : -1;
}

struct ScanBridge {
  FILE* stream;
};

int ScanRead(void* cookie, char* bytes, int count) {
  auto* bridge = static_cast<ScanBridge*>(cookie);
  size_t n = gesher::stdio::Read(bytes, 1, static_cast<size_t>(count), bridge->stream, true);
  return static_cast<int>(n);
}

int ScanClose(void*) { return 0; }

}  // namespace

extern "C" {

FILE* fdopen(int fd, const char* mode) {
  int requested;
  char crt_mode[4];
  if (!gesher::stdio::ParseMode(mode, &requested, crt_mode)) return errno = EINVAL, nullptr;
  int actual = gesher::GetFileStatusFlags(fd);
  if (actual < 0) return nullptr;
  int access = actual & O_ACCMODE;
  if (access != O_RDWR && access != (requested & O_ACCMODE)) return errno = EINVAL, nullptr;
  if ((requested & O_APPEND) != 0 && (actual & O_APPEND) == 0) {
    if (::fcntl(fd, F_SETFL, actual | O_APPEND) < 0) return nullptr;
  }
  if ((requested & O_CLOEXEC) != 0) {
    int fd_flags = ::fcntl(fd, F_GETFD);
    if (fd_flags < 0 || ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) return nullptr;
  }
  if (crt_mode[0] == 'a') crt_mode[0] = 'w';
  return gesher::stdio::OpenDescriptor(fd, crt_mode, requested);
}

FILE* fopen(const char* path, const char* mode) {
  int flags;
  char crt_mode[4];
  if (!gesher::stdio::ParseMode(mode, &flags, crt_mode)) return errno = EINVAL, nullptr;
  int fd = open(path, flags | O_LARGEFILE, 0666);
  if (fd < 0) return nullptr;
  FILE* stream = fdopen(fd, mode);
  if (stream == nullptr) {
    int saved = errno;
    close(fd);
    errno = saved;
    return nullptr;
  }
  if (mode[0] == 'a') lseek(fd, 0, SEEK_END);
  return stream;
}

FILE* fopen64(const char* path, const char* mode) { return fopen(path, mode); }

// The stream-lifetime bridge (gesher/stdio.h's gesher_fclose_state): fclose,
// reporting through `retired_out` whether the shared stream owner already
// dropped the stream's metadata (set once the stream is forgotten, before the
// host closes it; an error before that leaves it zero).
int gesher_fclose_state(FILE* stream, int* retired_out) {
  if (retired_out) *retired_out = 0;
  if (stream == nullptr) return errno = EINVAL, EOF;
  gesher::stdio::StreamGuard guard(stream);
  if (!guard) return EOF;
  int fd = fileno(stream);
  int flushed = gesher::stdio::FlushOutput(stream);
  int flush_error = errno;
  gesher::stdio::Forget(stream);
  if (retired_out) *retired_out = 1;
  using FcloseFn = int (*)(FILE*);
  static FcloseFn fclose_fn = gesher::host::Resolve<FcloseFn>("fclose");
  int result = fclose_fn(stream);
  if (result == 0 && fd >= 0) gesher::ForgetOfd(fd);
  if (result == EOF) return EOF;
  if (flushed < 0) {
    errno = flush_error;
    return EOF;
  }
  return 0;
}

int fclose(FILE* stream) { return gesher_fclose_state(stream, nullptr); }

// As gesher_fclose_state, for freopen: `retired_out` is set once the original
// stream is forgotten (every failure after validation still closes it).
FILE* gesher_freopen_state(const char* path, const char* mode, FILE* stream, int* retired_out) {
  if (retired_out) *retired_out = 0;
  if (stream == nullptr) return errno = EINVAL, nullptr;
  gesher::stdio::StreamGuard guard(stream);
  if (!guard) return nullptr;
  int flags;
  char crt_mode[4];
  auto fail = [&]() -> FILE* {
    gesher::stdio::Forget(stream);
    if (retired_out) *retired_out = 1;
    using FcloseFn = int (*)(FILE*);
    static FcloseFn fclose_fn = gesher::host::Resolve<FcloseFn>("fclose");
    fclose_fn(stream);
    return nullptr;
  };
  if (!gesher::stdio::ParseMode(mode, &flags, crt_mode)) {
    fail();
    return errno = EINVAL, nullptr;
  }
  if (path == nullptr) {
    fail();
    return errno = EOPNOTSUPP, nullptr;
  }
  gesher::HostPath host;
  switch (gesher::MapPath(path, &host)) {
    case gesher::PathKind::kFile: {
      bool is_write = (flags & O_ACCMODE) != O_RDONLY ||
                      (flags & (O_CREAT | O_TRUNC | O_APPEND)) != 0;
      if (!gesher::CheckExternalStorageAccess(
              host, is_write ? gesher::AccessKind::kWrite : gesher::AccessKind::kRead)) {
        int saved = errno;
        fail();
        return errno = saved, nullptr;
      }
      break;
    }
    case gesher::PathKind::kNull:
      host = "/dev/null";
      break;
    case gesher::PathKind::kMissing:
      fail();
      return errno = ENOENT, nullptr;
    default:
      fail();
      return errno = EACCES, nullptr;
  }
  int old_fd = fileno(stream);
  gesher::stdio::FlushOutput(stream);
  using FreopenFn = FILE* (*)(const char*, const char*, FILE*);
  static FreopenFn freopen_fn = gesher::host::Resolve<FreopenFn>("freopen");
  std::string host_mode = crt_mode;
  if (mode[0] == 'w' && (flags & O_EXCL) != 0) host_mode += 'x';
  if (retired_out) *retired_out = 1;  // the host's freopen closes the original
  FILE* result = freopen_fn(host.c_str(), host_mode.c_str(), stream);
  if (result == nullptr) {
    gesher::stdio::Forget(stream);
    if (old_fd >= 0) gesher::ForgetOfd(old_fd);
    return nullptr;
  }
  int new_fd = fileno(result);
  gesher::RegisterOfd(new_fd, flags | O_LARGEFILE);
  if (gesher::stdio::PrepareReopenedStream(result, flags) < 0) {
    gesher::stdio::Forget(result);
    using FcloseFn = int (*)(FILE*);
    static FcloseFn fclose_fn = gesher::host::Resolve<FcloseFn>("fclose");
    fclose_fn(result);
    gesher::ForgetOfd(new_fd);
    return nullptr;
  }
  if ((flags & O_APPEND) != 0) lseek(new_fd, 0, SEEK_END);
  return result;
}

FILE* freopen(const char* path, const char* mode, FILE* stream) {
  return gesher_freopen_state(path, mode, stream, nullptr);
}

FILE* freopen64(const char* path, const char* mode, FILE* stream) {
  return freopen(path, mode, stream);
}

int fileno(FILE* stream) {
  if (stream == nullptr) return errno = EBADF, -1;
  int fd = gesher::host::Resolve<int (*)(FILE*)>("fileno")(stream);
  if (fd < 0) gesher::FailWithLastError();
  return fd;
}

int setvbuf(FILE* stream, char* buf, int mode, size_t size) {
  gesher::stdio::StreamGuard guard(stream);
  if (!guard) return EOF;
  gesher::stdio::StreamBuffer::Mode buffer_mode;
  switch (mode) {
    case _IONBF: buffer_mode = gesher::stdio::StreamBuffer::Mode::kNone; break;
    case _IOLBF: buffer_mode = gesher::stdio::StreamBuffer::Mode::kLine; break;
    case _IOFBF: buffer_mode = gesher::stdio::StreamBuffer::Mode::kFull; break;
    default: return errno = EINVAL, EOF;
  }
  auto state = gesher::stdio::Find(stream, false);
  if (!state) return EOF;
  int fd = state->fd;
  return state->buffer.Configure(buffer_mode, buf, size,
                                 [fd](const char* bytes, unsigned count) {
                                   return ::write(fd, bytes, count);
                                 });
}

void setbuf(FILE* stream, char* buf) {
  if (buf != nullptr) {
    setvbuf(stream, buf, _IOFBF, BUFSIZ);
  } else {
    setvbuf(stream, nullptr, _IONBF, 0);
  }
}

int fflush(FILE* stream) { return gesher::stdio::Flush(stream, false); }
int fflush_unlocked(FILE* stream) { return gesher::stdio::Flush(stream, true); }

int fseek(FILE* stream, long offset, int whence) {
  return gesher::stdio::Seek(stream, offset, whence) < 0 ? -1 : 0;
}
int fseeko(FILE* stream, off_t offset, int whence) {
  return gesher::stdio::Seek(stream, offset, whence) < 0 ? -1 : 0;
}
int fseeko64(FILE* stream, int64_t offset, int whence) {
  return gesher::stdio::Seek(stream, offset, whence) < 0 ? -1 : 0;
}
long ftell(FILE* stream) { return static_cast<long>(gesher::stdio::Tell(stream)); }
off_t ftello(FILE* stream) { return static_cast<off_t>(gesher::stdio::Tell(stream)); }
int64_t ftello64(FILE* stream) { return gesher::stdio::Tell(stream); }
void rewind(FILE* stream) {
  gesher::stdio::Seek(stream, 0, SEEK_SET);
  gesher::stdio::Clear(stream, false);
}
int fgetpos(FILE* stream, fpos_t* pos) {
  int64_t tell = gesher::stdio::Tell(stream);
  if (tell < 0) return -1;
  // Darwin's fpos_t leads with the byte offset.
  memset(pos, 0, sizeof(*pos));
  *reinterpret_cast<off_t*>(pos) = static_cast<off_t>(tell);
  return 0;
}
int fsetpos(FILE* stream, const fpos_t* pos) {
  return gesher::stdio::Seek(stream, *reinterpret_cast<const off_t*>(pos), SEEK_SET) < 0 ? -1 : 0;
}

int feof(FILE* stream) { return gesher::stdio::Eof(stream, false); }
int feof_unlocked(FILE* stream) { return gesher::stdio::Eof(stream, true); }
int ferror(FILE* stream) { return gesher::stdio::Error(stream, false); }
int ferror_unlocked(FILE* stream) { return gesher::stdio::Error(stream, true); }
void clearerr(FILE* stream) { gesher::stdio::Clear(stream, false); }
void clearerr_unlocked(FILE* stream) { gesher::stdio::Clear(stream, true); }

size_t fread(void* bytes, size_t size, size_t count, FILE* stream) {
  return gesher::stdio::Read(bytes, size, count, stream, false);
}
size_t fread_unlocked(void* bytes, size_t size, size_t count, FILE* stream) {
  return gesher::stdio::Read(bytes, size, count, stream, true);
}
size_t fwrite(const void* bytes, size_t size, size_t count, FILE* stream) {
  return gesher::stdio::Write(bytes, size, count, stream, false);
}
size_t fwrite_unlocked(const void* bytes, size_t size, size_t count, FILE* stream) {
  return gesher::stdio::Write(bytes, size, count, stream, true);
}

char* fgets(char* bytes, int count, FILE* stream) {
  return gesher::stdio::ReadLine(bytes, count, stream, false);
}
char* fgets_unlocked(char* bytes, int count, FILE* stream) {
  return gesher::stdio::ReadLine(bytes, count, stream, true);
}

ssize_t getdelim(char** lineptr, size_t* n, int delim, FILE* stream) {
  return static_cast<ssize_t>(gesher::stdio::ReadDelimited(lineptr, n, delim, stream, false));
}
ssize_t getline(char** lineptr, size_t* n, FILE* stream) {
  return getdelim(lineptr, n, '\n', stream);
}

int fgetc(FILE* stream) { return gesher::stdio::Get(stream, false); }
int getc(FILE* stream) { return gesher::stdio::Get(stream, false); }
int getchar() { return gesher::stdio::Get(StandardStream(0), false); }
int fgetc_unlocked(FILE* stream) { return gesher::stdio::Get(stream, true); }
int getc_unlocked(FILE* stream) { return gesher::stdio::Get(stream, true); }
int getchar_unlocked() { return gesher::stdio::Get(StandardStream(0), true); }

int ungetc(int value, FILE* stream) {
  gesher::stdio::StreamGuard guard(stream);
  if (!guard) return EOF;
  auto state = gesher::stdio::Find(stream, false);
  if (!state) return EOF;
  int fd = state->fd;
  return state->buffer.Unget(value, [fd](const char* bytes, unsigned count) {
    return ::write(fd, bytes, count);
  });
}

int fputc(int value, FILE* stream) { return gesher::stdio::Put(value, stream, false); }
int putc(int value, FILE* stream) { return gesher::stdio::Put(value, stream, false); }
int putchar(int value) { return gesher::stdio::Put(value, StandardStream(1), false); }
int fputc_unlocked(int value, FILE* stream) { return gesher::stdio::Put(value, stream, true); }
int putc_unlocked(int value, FILE* stream) { return gesher::stdio::Put(value, stream, true); }
int putchar_unlocked(int value) { return gesher::stdio::Put(value, StandardStream(1), true); }

int fputs(const char* text, FILE* stream) {
  size_t length = strlen(text);
  return gesher::stdio::Write(text, 1, length, stream, false) == length ? 0 : EOF;
}
int fputs_unlocked(const char* text, FILE* stream) {
  size_t length = strlen(text);
  return gesher::stdio::Write(text, 1, length, stream, true) == length ? 0 : EOF;
}
int puts(const char* text) {
  FILE* out = StandardStream(1);
  if (fputs(text, out) == EOF) return EOF;
  return fputc('\n', out);
}

int vfprintf(FILE* stream, const char* format, va_list ap) {
  return FormatToStream(stream, format, ap);
}
int fprintf(FILE* stream, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vfprintf(stream, format, ap);
  va_end(ap);
  return result;
}
int vprintf(const char* format, va_list ap) { return vfprintf(StandardStream(1), format, ap); }
int printf(const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vprintf(format, ap);
  va_end(ap);
  return result;
}
int vsnprintf(char* buffer, size_t size, const char* format, va_list ap) {
  using VsnprintfFn = int (*)(char*, size_t, const char*, va_list);
  static VsnprintfFn fn = gesher::host::Resolve<VsnprintfFn>("vsnprintf");
  return fn(buffer, size, format, ap);
}
int snprintf(char* buffer, size_t size, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vsnprintf(buffer, size, format, ap);
  va_end(ap);
  return result;
}
int vsprintf(char* buffer, const char* format, va_list ap) {
  return vsnprintf(buffer, SIZE_MAX, format, ap);
}
int sprintf(char* buffer, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vsprintf(buffer, format, ap);
  va_end(ap);
  return result;
}
int vasprintf(char** out, const char* format, va_list ap) {
  va_list measure;
  va_copy(measure, ap);
  int needed = vsnprintf(nullptr, 0, format, measure);
  va_end(measure);
  if (needed < 0) return -1;
  *out = static_cast<char*>(malloc(static_cast<size_t>(needed) + 1));
  if (*out == nullptr) return -1;
  return vsnprintf(*out, static_cast<size_t>(needed) + 1, format, ap);
}
int asprintf(char** out, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vasprintf(out, format, ap);
  va_end(ap);
  return result;
}
int vdprintf(int fd, const char* format, va_list ap) {
  va_list measure;
  va_copy(measure, ap);
  int needed = vsnprintf(nullptr, 0, format, measure);
  va_end(measure);
  if (needed < 0) return -1;
  std::string buffer(static_cast<size_t>(needed) + 1, '\0');
  int written = vsnprintf(buffer.data(), buffer.size(), format, ap);
  if (written < 0) return -1;
  ssize_t n = write(fd, buffer.data(), static_cast<size_t>(written));
  return n == written ? written : -1;
}
int dprintf(int fd, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vdprintf(fd, format, ap);
  va_end(ap);
  return result;
}

int vfscanf(FILE* stream, const char* format, va_list ap) {
  using FunopenFn = FILE* (*)(void*, int (*)(void*, char*, int), int (*)(void*, const char*, int),
                              fpos_t (*)(void*, fpos_t, int), int (*)(void*));
  static FunopenFn funopen_fn = gesher::host::Resolve<FunopenFn>("funopen");
  using VfscanfFn = int (*)(FILE*, const char*, va_list);
  static VfscanfFn vfscanf_fn = gesher::host::Resolve<VfscanfFn>("vfscanf");
  using FcloseFn = int (*)(FILE*);
  static FcloseFn fclose_fn = gesher::host::Resolve<FcloseFn>("fclose");
  ScanBridge bridge{stream};
  gesher::stdio::Lock(stream);
  FILE* scan_stream = funopen_fn(&bridge, ScanRead, nullptr, nullptr, ScanClose);
  if (scan_stream == nullptr) {
    gesher::stdio::Unlock(stream);
    return EOF;
  }
  int result = vfscanf_fn(scan_stream, format, ap);
  fclose_fn(scan_stream);
  gesher::stdio::Unlock(stream);
  return result;
}
int fscanf(FILE* stream, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vfscanf(stream, format, ap);
  va_end(ap);
  return result;
}
int vscanf(const char* format, va_list ap) { return vfscanf(StandardStream(0), format, ap); }
int scanf(const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vscanf(format, ap);
  va_end(ap);
  return result;
}
int vsscanf(const char* text, const char* format, va_list ap) {
  using VsscanfFn = int (*)(const char*, const char*, va_list);
  static VsscanfFn fn = gesher::host::Resolve<VsscanfFn>("vsscanf");
  return fn(text, format, ap);
}
int sscanf(const char* text, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vsscanf(text, format, ap);
  va_end(ap);
  return result;
}

void flockfile(FILE* stream) { gesher::stdio::Lock(stream); }
void funlockfile(FILE* stream) { gesher::stdio::Unlock(stream); }
int ftrylockfile(FILE* stream) { return gesher::stdio::TryLock(stream); }

void perror(const char* message) {
  FILE* out = StandardStream(2);
  if (message != nullptr && *message != '\0') {
    fputs(message, out);
    fputs(": ", out);
  }
  fputs(strerror(errno), out);
  fputc('\n', out);
}

FILE* tmpfile() {
  const char* tmpdir = getenv("TMPDIR");
  std::string pattern = (tmpdir != nullptr && *tmpdir != '\0' ? tmpdir : "/tmp");
  pattern += "/gesher-tmpfile-XXXXXX";
  int fd = mkstemp(pattern.data());
  if (fd < 0) return nullptr;
  unlink(pattern.c_str());
  FILE* stream = fdopen(fd, "w+b");
  if (stream == nullptr) close(fd);
  return stream;
}

FILE* tmpfile64() { return tmpfile(); }

int fwide(FILE* stream, int mode) { return gesher::stdio::Orient(stream, mode, false); }

// Wide I/O: guest wchar_t and Darwin wchar_t are both 32-bit Unicode;
// conversion is UTF-8, the encoding Android stdio uses in practice.
wint_t fgetwc(FILE* stream) {
  int first = fgetc(stream);
  if (first == EOF) return WEOF;
  unsigned char lead = static_cast<unsigned char>(first);
  if (lead < 0x80) return lead;
  int extra = (lead & 0xE0) == 0xC0 ? 1 : (lead & 0xF0) == 0xE0 ? 2 : (lead & 0xF8) == 0xF0 ? 3 : -1;
  if (extra < 0) {
    errno = EILSEQ;
    gesher::stdio::SetError(stream, EILSEQ);
    return WEOF;
  }
  uint32_t code = lead & (0x7F >> (extra + 1));
  for (int i = 0; i < extra; ++i) {
    int next = fgetc(stream);
    if (next == EOF || (next & 0xC0) != 0x80) {
      errno = EILSEQ;
      gesher::stdio::SetError(stream, EILSEQ);
      return WEOF;
    }
    code = (code << 6) | (next & 0x3F);
  }
  return static_cast<wint_t>(code);
}
wint_t getwc(FILE* stream) { return fgetwc(stream); }
wint_t getwchar() { return fgetwc(StandardStream(0)); }

wint_t fputwc(wchar_t value, FILE* stream) {
  uint32_t code = static_cast<uint32_t>(value);
  char bytes[4];
  int count;
  if (code < 0x80) {
    bytes[0] = static_cast<char>(code);
    count = 1;
  } else if (code < 0x800) {
    bytes[0] = static_cast<char>(0xC0 | (code >> 6));
    bytes[1] = static_cast<char>(0x80 | (code & 0x3F));
    count = 2;
  } else if (code < 0x10000) {
    bytes[0] = static_cast<char>(0xE0 | (code >> 12));
    bytes[1] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    bytes[2] = static_cast<char>(0x80 | (code & 0x3F));
    count = 3;
  } else if (code <= 0x10FFFF) {
    bytes[0] = static_cast<char>(0xF0 | (code >> 18));
    bytes[1] = static_cast<char>(0x80 | ((code >> 12) & 0x3F));
    bytes[2] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    bytes[3] = static_cast<char>(0x80 | (code & 0x3F));
    count = 4;
  } else {
    errno = EILSEQ;
    return WEOF;
  }
  return gesher::stdio::Write(bytes, 1, static_cast<size_t>(count), stream, false) ==
                 static_cast<size_t>(count)
             ? static_cast<wint_t>(value)
             : WEOF;
}
wint_t putwc(wchar_t value, FILE* stream) { return fputwc(value, stream); }
wint_t putwchar(wchar_t value) { return fputwc(value, StandardStream(1)); }

wchar_t* fgetws(wchar_t* text, int count, FILE* stream) {
  if (count <= 0) return nullptr;
  int used = 0;
  while (used < count - 1) {
    wint_t value = fgetwc(stream);
    if (value == WEOF) {
      if (used == 0) return nullptr;
      break;
    }
    text[used++] = static_cast<wchar_t>(value);
    if (value == L'\n') break;
  }
  text[used] = L'\0';
  return text;
}

int fputws(const wchar_t* text, FILE* stream) {
  for (const wchar_t* p = text; *p != L'\0'; ++p) {
    if (fputwc(*p, stream) == WEOF) return EOF;
  }
  return 0;
}

int vfwprintf(FILE* stream, const wchar_t* format, va_list ap) {
  // Format wide with the host into a wide buffer, then encode UTF-8.
  using VswprintfFn = int (*)(wchar_t*, size_t, const wchar_t*, va_list);
  static VswprintfFn vswprintf_fn = gesher::host::Resolve<VswprintfFn>("vswprintf");
  va_list measure;
  va_copy(measure, ap);
  int needed = vswprintf_fn(nullptr, 0, format, measure);
  va_end(measure);
  if (needed < 0) {
    // Host vswprintf may refuse a null buffer; grow from a guess.
    needed = 256;
    for (;;) {
      std::wstring buffer(static_cast<size_t>(needed) + 1, L'\0');
      va_list retry;
      va_copy(retry, ap);
      int written = vswprintf_fn(buffer.data(), buffer.size(), format, retry);
      va_end(retry);
      if (written >= 0) {
        needed = written;
        for (int i = 0; i < written; ++i) {
          if (fputwc(buffer[static_cast<size_t>(i)], stream) == WEOF) return -1;
        }
        return written;
      }
      if (needed > (1 << 24)) return -1;
      needed *= 2;
    }
  }
  std::wstring buffer(static_cast<size_t>(needed) + 1, L'\0');
  int written = vswprintf_fn(buffer.data(), buffer.size(), format, ap);
  if (written < 0) return -1;
  for (int i = 0; i < written; ++i) {
    if (fputwc(buffer[static_cast<size_t>(i)], stream) == WEOF) return -1;
  }
  return written;
}
int fwprintf(FILE* stream, const wchar_t* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vfwprintf(stream, format, ap);
  va_end(ap);
  return result;
}
int vwprintf(const wchar_t* format, va_list ap) {
  return vfwprintf(StandardStream(1), format, ap);
}
int wprintf(const wchar_t* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vwprintf(format, ap);
  va_end(ap);
  return result;
}
int vswprintf(wchar_t* buffer, size_t size, const wchar_t* format, va_list ap) {
  using VswprintfFn = int (*)(wchar_t*, size_t, const wchar_t*, va_list);
  static VswprintfFn fn = gesher::host::Resolve<VswprintfFn>("vswprintf");
  return fn(buffer, size, format, ap);
}
int swprintf(wchar_t* buffer, size_t size, const wchar_t* format, ...) {
  va_list ap;
  va_start(ap, format);
  int result = vswprintf(buffer, size, format, ap);
  va_end(ap);
  return result;
}

}  // extern "C"
