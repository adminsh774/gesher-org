// gesher-base: sync fences on Darwin. A fence is a pollable fd (a pipe
// whose read end is the guest fd) plus signaled state; the graphics
// layer (Phase 3) creates fences and signals them when GPU work
// completes. Guest ioctls SYNC_IOC_FILE_INFO / SYNC_IOC_WAIT answer
// from the state.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

#include <linux/sync_file.h>

namespace gesher {
namespace {

struct FenceState {
  int read_fd = -1;
  int write_fd = -1;
  std::atomic<bool> signaled{false};
  std::atomic<int> status{0};  // 0 active, 1 signaled, -1 error
  std::atomic<uint64_t> timestamp_ns{0};
  std::string name;
  ~FenceState() {
    if (write_fd >= 0) host::close()(write_fd);
  }
};

std::mutex g_mutex;
std::map<int, std::shared_ptr<FenceState>> g_fences;

std::shared_ptr<FenceState> LookupFence(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_fences.find(fd);
  return it == g_fences.end() ? nullptr : it->second;
}

uint64_t NowNs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

}  // namespace

int CreateSyncFence(const char* name) {
  int pair[2];
  using PipeFn = int (*)(int*);
  static PipeFn pipe_fn = host::Resolve<PipeFn>("pipe");
  if (pipe_fn(pair) < 0) return FailWithLastError();
  auto state = std::make_shared<FenceState>();
  state->read_fd = pair[0];
  state->write_fd = pair[1];
  state->name = name != nullptr ? name : "gesher-fence";
  RegisterOfd(pair[0], O_RDONLY);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_fences[pair[0]] = state;
  return pair[0];
}

void SignalSyncFence(int fd, int status) {
  auto state = LookupFence(fd);
  if (state == nullptr) return;
  bool expected = false;
  if (!state->signaled.compare_exchange_strong(expected, true)) return;
  state->status.store(status);
  state->timestamp_ns.store(NowNs());
  char byte = 1;
  host::write()(state->write_fd, &byte, 1);
}

int RegisterFenceFd(int fd) {
  // A fence received over binder: its pipe already carries the signal byte
  // (only completed fences travel), so the state starts signaled.
  auto state = std::make_shared<FenceState>();
  state->read_fd = fd;
  state->signaled.store(true);
  state->status.store(1);
  state->timestamp_ns.store(NowNs());
  state->name = "gesher-fence";
  RegisterOfd(fd, O_RDONLY);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_fences[fd] = state;
  return fd;
}

bool IsSyncFence(int fd) { return LookupFence(fd) != nullptr; }

void ForgetSyncFence(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_fences.erase(fd);
}

void CopySyncFenceRegistration(int from, int to) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_fences.find(from);
  if (it != g_fences.end()) g_fences[to] = it->second;
}

int SyncFenceIoctl(int fd, unsigned long request, void* arg) {
  auto state = LookupFence(fd);
  if (state == nullptr) {
    errno = ENOTTY;
    return -1;
  }
  switch (request) {
    case SYNC_IOC_FILE_INFO: {
      auto* info = static_cast<struct sync_file_info*>(arg);
      memset(info, 0, sizeof(*info));
      strncpy(info->name, state->name.c_str(), sizeof(info->name) - 1);
      info->status = state->signaled.load() ? (state->status.load() == 0 ? 1 : state->status.load())
                                            : 0;
      info->flags = 0;
      info->num_fences = 1;
      if (info->sync_fence_info != 0 && info->num_fences > 0) {
        auto* fence_info = reinterpret_cast<struct sync_fence_info*>(info->sync_fence_info);
        memset(fence_info, 0, sizeof(*fence_info));
        strncpy(fence_info->obj_name, "gesher", sizeof(fence_info->obj_name) - 1);
        strncpy(fence_info->driver_name, "gesher", sizeof(fence_info->driver_name) - 1);
        fence_info->status = info->status;
        fence_info->timestamp_ns = state->timestamp_ns.load();
      }
      return 0;
    }
    case SYNC_IOC_MERGE:
      // As on Win32: not implemented; libsync's sync_merge then fails.
      errno = ENOTTY;
      return -1;
    default:
      errno = ENOTTY;
      return -1;
  }
}

}  // namespace gesher
