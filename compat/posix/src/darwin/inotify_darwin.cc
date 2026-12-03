// gesher-base: inotify on Darwin over kqueue EVFILT_VNODE. Each watch is
// a knote on the watched file; events translate to Linux inotify masks.
// Directory watches report child events by diffing directory listings
// (kqueue reports the directory changed, not which child), which matches
// how Android's FileObserver consumers use it.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "../internal.h"
#include "../storage_policy.h"
#include "../ofd_internal.h"
#include "host_libc.h"

#include <sys/inotify.h>

namespace gesher {
namespace {

constexpr int kHostEvfiltVnode = -4;
constexpr unsigned short kHostEvAdd = 0x0001;
[[maybe_unused]] constexpr unsigned short kHostEvDelete = 0x0002;  // rm_watch closes the fd; EV_DELETE is never issued
constexpr unsigned short kHostEvEnable = 0x0004;
constexpr unsigned short kHostEvClear = 0x0020;
constexpr unsigned int kNoteDelete = 0x0001;
constexpr unsigned int kNoteWrite = 0x0002;
constexpr unsigned int kNoteExtend = 0x0004;
constexpr unsigned int kNoteAttrib = 0x0008;
constexpr unsigned int kNoteLink = 0x0010;
constexpr unsigned int kNoteRename = 0x0020;
constexpr unsigned int kNoteRevoke = 0x0040;

struct HostKevent {
  uintptr_t ident;
  short filter;
  unsigned short flags;
  unsigned int fflags;
  intptr_t data;
  void* udata;
};

struct Watch {
  int wd = 0;
  int file_fd = -1;  // host fd the knote watches
  std::string path;  // host path
  uint32_t mask = 0;
  bool is_dir = false;
  std::set<std::string> children;  // for directory diffs
  bool oneshot = false;
};

struct InotifyState {
  int kqueue_fd = -1;
  int next_wd = 1;
  std::map<int, std::shared_ptr<Watch>> watches;      // wd -> watch
  std::map<int, std::shared_ptr<Watch>> by_file_fd;   // host fd -> watch
  std::vector<unsigned char> pending;                  // encoded events
};

std::mutex g_mutex;
std::map<int, std::shared_ptr<InotifyState>> g_instances;

std::shared_ptr<InotifyState> Lookup(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_instances.find(fd);
  return it == g_instances.end() ? nullptr : it->second;
}

std::set<std::string> ListChildren(const std::string& path) {
  std::set<std::string> children;
  using OpendirFn = void* (*)(const char*);
  using ReaddirFn = void* (*)(void*);
  using ClosedirFn = int (*)(void*);
  static OpendirFn opendir_fn = host::Resolve<OpendirFn>("opendir");
  static ReaddirFn readdir_fn = host::Resolve<ReaddirFn>("readdir");
  static ClosedirFn closedir_fn = host::Resolve<ClosedirFn>("closedir");
  void* dir = opendir_fn(path.c_str());
  if (dir == nullptr) return children;
  struct HostDirent {
    uint64_t d_ino;
    uint64_t d_seekoff;
    uint16_t d_reclen;
    uint16_t d_namlen;
    uint8_t d_type;
    char d_name[1024];
  };
  while (void* raw = readdir_fn(dir)) {
    const auto* entry = static_cast<const HostDirent*>(raw);
    std::string name(entry->d_name, entry->d_namlen);
    if (name != "." && name != "..") children.insert(name);
  }
  closedir_fn(dir);
  return children;
}

void EmitEvent(InotifyState* state, const Watch& watch, uint32_t mask, const std::string& name) {
  if ((watch.mask & mask) == 0 && mask != IN_IGNORED && mask != IN_Q_OVERFLOW) return;
  struct inotify_event event{};
  event.wd = watch.wd;
  event.mask = mask | (watch.is_dir && !name.empty() ? IN_ISDIR : 0);
  event.cookie = 0;
  event.len = name.empty() ? 0 : static_cast<uint32_t>(name.size() + 1);
  size_t at = state->pending.size();
  state->pending.resize(at + sizeof(event) + event.len, 0);
  memcpy(state->pending.data() + at, &event, sizeof(event));
  if (!name.empty()) {
    memcpy(state->pending.data() + at + sizeof(event), name.c_str(), name.size() + 1);
  }
}

void DrainKqueue(InotifyState* state) {
  using KeventFn = int (*)(int, const HostKevent*, int, HostKevent*, int, const struct timespec*);
  static KeventFn kevent_fn = host::Resolve<KeventFn>("kevent");
  struct timespec zero{0, 0};
  HostKevent events[16];
  int count = kevent_fn(state->kqueue_fd, nullptr, 0, events, 16, &zero);
  for (int i = 0; i < count; ++i) {
    int file_fd = static_cast<int>(events[i].ident);
    auto it = state->by_file_fd.find(file_fd);
    if (it == state->by_file_fd.end()) continue;
    Watch& watch = *it->second;
    unsigned int notes = events[i].fflags;
    if (watch.is_dir) {
      std::set<std::string> now = ListChildren(watch.path);
      for (const std::string& child : now) {
        if (watch.children.count(child) == 0) {
          EmitEvent(state, watch, IN_CREATE, child);
        }
      }
      for (const std::string& child : watch.children) {
        if (now.count(child) == 0) {
          EmitEvent(state, watch, IN_DELETE, child);
        }
      }
      if (notes & (kNoteWrite | kNoteExtend)) {
        EmitEvent(state, watch, IN_MODIFY, "");
      }
      watch.children = now;
    } else {
      if (notes & (kNoteWrite | kNoteExtend)) EmitEvent(state, watch, IN_MODIFY, "");
      if (notes & kNoteAttrib) EmitEvent(state, watch, IN_ATTRIB, "");
    }
    if (notes & kNoteDelete) {
      EmitEvent(state, watch, IN_DELETE_SELF, "");
      EmitEvent(state, watch, IN_IGNORED, "");
      state->watches.erase(watch.wd);
      state->by_file_fd.erase(it);
      host::close()(file_fd);
      continue;
    }
    if (notes & kNoteRename) EmitEvent(state, watch, IN_MOVE_SELF, "");
    if (notes & kNoteRevoke) EmitEvent(state, watch, IN_IGNORED, "");
    if (watch.oneshot) {
      EmitEvent(state, watch, IN_IGNORED, "");
      state->watches.erase(watch.wd);
      state->by_file_fd.erase(it);
      host::close()(file_fd);
    }
  }
}

}  // namespace

bool IsInotify(int fd) { return Lookup(fd) != nullptr; }

void ForgetInotify(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_instances.erase(fd);
}

void CopyInotifyRegistration(int from, int to) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_instances.find(from);
  if (it != g_instances.end()) g_instances[to] = it->second;
}

ssize_t InotifyRead(int fd, void* buf, size_t count) {
  auto state = Lookup(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  bool nonblocking = (GetFileStatusFlags(fd) & O_NONBLOCK) != 0;
  while (true) {
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      DrainKqueue(state.get());
      if (!state->pending.empty()) {
        size_t available = state->pending.size();
        size_t first_event = sizeof(struct inotify_event);
        if (count < first_event) {
          errno = EINVAL;
          return -1;
        }
        size_t copy = available < count ? available : count;
        // Never split an event.
        size_t at = 0;
        while (at + sizeof(struct inotify_event) <= copy) {
          const auto* event =
              reinterpret_cast<const struct inotify_event*>(state->pending.data() + at);
          size_t event_size = sizeof(struct inotify_event) + event->len;
          if (at + event_size > copy) break;
          at += event_size;
        }
        if (at == 0) {
          errno = EINVAL;
          return -1;
        }
        memcpy(buf, state->pending.data(), at);
        state->pending.erase(state->pending.begin(), state->pending.begin() + at);
        return static_cast<ssize_t>(at);
      }
    }
    if (nonblocking) {
      errno = EAGAIN;
      return -1;
    }
    struct pollfd pfd{state->kqueue_fd, POLLIN, 0};
    if (poll(&pfd, 1, -1) < 0) return -1;
  }
}

}  // namespace gesher

extern "C" {

int inotify_init1(int flags) {
  if (flags & ~(IN_CLOEXEC | IN_NONBLOCK)) {
    errno = EINVAL;
    return -1;
  }
  using KqueueFn = int (*)();
  static KqueueFn kqueue_fn = gesher::host::Resolve<KqueueFn>("kqueue");
  int fd = kqueue_fn();
  if (fd < 0) return gesher::FailWithLastError();
  if (flags & IN_CLOEXEC) gesher::host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  gesher::RegisterOfd(fd, O_RDONLY | (flags & IN_NONBLOCK ? O_NONBLOCK : 0));
  auto state = std::make_shared<gesher::InotifyState>();
  state->kqueue_fd = fd;
  std::lock_guard<std::mutex> lock(gesher::g_mutex);
  gesher::g_instances[fd] = state;
  return fd;
}

int inotify_init(void) { return inotify_init1(0); }

int inotify_add_watch(int fd, const char* pathname, uint32_t mask) {
  auto state = gesher::Lookup(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  gesher::HostPath host;
  if (!gesher::DiskPath(pathname, &host, ENOENT)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kRead)) return -1;
  struct stat st;
  if (gesher::host::stat()(host.c_str(), &st) < 0) return gesher::FailWithLastError();
  bool is_dir = S_ISDIR(st.st_mode);
  if ((mask & IN_ONLYDIR) && !is_dir) {
    errno = ENOTDIR;
    return -1;
  }
  int file_fd = gesher::host::open()(host.c_str(), O_RDONLY);
  if (file_fd < 0) return gesher::FailWithLastError();

  std::lock_guard<std::mutex> lock(gesher::g_mutex);
  // Existing watch on the same path: merge masks (Linux returns same wd).
  for (auto& [wd, watch] : state->watches) {
    if (watch->path == host) {
      watch->mask = (mask & IN_MASK_ADD) ? (watch->mask | mask) : mask;
      gesher::host::close()(file_fd);
      return wd;
    }
  }
  auto watch = std::make_shared<gesher::Watch>();
  watch->wd = state->next_wd++;
  watch->file_fd = file_fd;
  watch->path = host;
  watch->mask = mask;
  watch->is_dir = is_dir;
  watch->oneshot = (mask & IN_ONESHOT) != 0;
  if (is_dir) watch->children = gesher::ListChildren(host);

  gesher::HostKevent change{};
  change.ident = static_cast<uintptr_t>(file_fd);
  change.filter = gesher::kHostEvfiltVnode;
  change.flags = gesher::kHostEvAdd | gesher::kHostEvEnable | gesher::kHostEvClear;
  change.fflags = gesher::kNoteDelete | gesher::kNoteWrite | gesher::kNoteExtend |
                  gesher::kNoteAttrib | gesher::kNoteLink | gesher::kNoteRename |
                  gesher::kNoteRevoke;
  using KeventFn = int (*)(int, const gesher::HostKevent*, int, gesher::HostKevent*, int,
                           const struct timespec*);
  static KeventFn kevent_fn = gesher::host::Resolve<KeventFn>("kevent");
  gesher::HostKevent out[1];
  int result = kevent_fn(state->kqueue_fd, &change, 1, out, 1, nullptr);
  if (result < 0) {
    gesher::host::close()(file_fd);
    return gesher::FailWithLastError();
  }
  state->watches[watch->wd] = watch;
  state->by_file_fd[file_fd] = watch;
  return watch->wd;
}

int inotify_rm_watch(int fd, int wd) {
  auto state = gesher::Lookup(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  std::lock_guard<std::mutex> lock(gesher::g_mutex);
  auto it = state->watches.find(wd);
  if (it == state->watches.end()) {
    errno = EINVAL;
    return -1;
  }
  gesher::EmitEvent(state.get(), *it->second, IN_IGNORED, "");
  gesher::host::close()(it->second->file_fd);
  state->by_file_fd.erase(it->second->file_fd);
  state->watches.erase(it);
  return 0;
}

}  // extern "C"

namespace gesher {
void InotifyForkLock() { g_mutex.lock(); }
void InotifyForkUnlock() { g_mutex.unlock(); }
// The inotify kqueue is not inherited: rebuild it and re-register every
// watch (the watched file descriptors are inherited).
void InotifyAfterFork() {
  using KqueueFn = int (*)();
  static KqueueFn kqueue_fn = host::Resolve<KqueueFn>("kqueue");
  using KeventFn = int (*)(int, const HostKevent*, int, HostKevent*, int, const struct timespec*);
  static KeventFn kevent_fn = host::Resolve<KeventFn>("kevent");
  for (auto& [fd, state] : g_instances) {
    int fresh = kqueue_fn();
    if (fresh < 0) continue;
    if (fresh != fd) {
      host::dup2()(fresh, fd);
      host::close()(fresh);
    }
    state->kqueue_fd = fd;
    state->pending.clear();
    for (auto& [wd, watch] : state->watches) {
      HostKevent change{};
      change.ident = static_cast<uintptr_t>(watch->file_fd);
      change.filter = kHostEvfiltVnode;
      change.flags = kHostEvAdd | kHostEvEnable | kHostEvClear;
      change.fflags = kNoteDelete | kNoteWrite | kNoteExtend | kNoteAttrib | kNoteLink |
                      kNoteRename | kNoteRevoke;
      HostKevent out[1];
      kevent_fn(fd, &change, 1, out, 1, nullptr);
    }
  }
}
}  // namespace gesher
