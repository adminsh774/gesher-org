// gesher-base: /dev/binder, over binderd (compat/binder/binderd.cc).
// The design matches binder.cc; the transport is a Unix stream socket
// ($TMPDIR/gesher-binder-<device>.sock) and file descriptors travel as
// SCM_RIGHTS ancillary data on the message that carries them, in
// description order. See docs/decisions/0015-services-binder-ipc.md.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <linux/android/binder.h>
#include <gesher/file_description.h>

#include "../binder_file_descriptions.h"
#include "../binder_internal.h"
#include "../binder_sg.h"
#include "../binder_wire.h"
#include "../internal.h"
#include "host_libc.h"

extern "C" {
using mach_port_t = uint32_t;
using kern_return_t = int;
mach_port_t mach_task_self();
kern_return_t mach_vm_read_overwrite(mach_port_t task, uint64_t address, uint64_t size,
                                     uint64_t data, uint64_t* out_size);
kern_return_t mach_vm_region(mach_port_t task, uint64_t* address, uint64_t* size, int flavor,
                             int* info, uint32_t* count, mach_port_t* object_name);
}

namespace gesher {
namespace {

namespace wire = binder_wire;

// --- socket transport -----------------------------------------------------------

bool ReadExact(int sock, void* buf, size_t n, std::vector<int>* rights) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (n > 0) {
    char control[CMSG_SPACE(sizeof(int) * 64)];
    struct iovec iov{p, n};
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (rights != nullptr) {
      msg.msg_control = control;
      msg.msg_controllen = sizeof(control);
    }
    using RecvmsgFn = ssize_t (*)(int, struct msghdr*, int);
    static RecvmsgFn recvmsg_fn = host::Resolve<RecvmsgFn>("recvmsg");
    ssize_t got = recvmsg_fn(sock, &msg, 0);
    if (got <= 0) return false;
    if (rights != nullptr && msg.msg_controllen >= CMSG_LEN(sizeof(int))) {
      for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
           cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
          size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
          const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
          for (size_t i = 0; i < count; ++i) rights->push_back(fds[i]);
        }
      }
    }
    p += got;
    n -= static_cast<size_t>(got);
  }
  return true;
}

bool WriteExact(int sock, const void* buf, size_t n, const std::vector<int>* rights) {
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  bool first = true;
  while (n > 0) {
    struct iovec iov{const_cast<uint8_t*>(p), n};
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    char control[CMSG_SPACE(sizeof(int) * 64)];
    if (first && rights != nullptr && !rights->empty()) {
      msg.msg_control = control;
      msg.msg_controllen = CMSG_SPACE(sizeof(int) * rights->size());
      struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN(sizeof(int) * rights->size());
      std::memcpy(CMSG_DATA(cmsg), rights->data(), sizeof(int) * rights->size());
    }
    using SendmsgFn = ssize_t (*)(int, const struct msghdr*, int);
    static SendmsgFn sendmsg_fn = host::Resolve<SendmsgFn>("sendmsg");
    ssize_t put = sendmsg_fn(sock, &msg, 0);
    if (put <= 0) return false;
    first = false;
    p += put;
    n -= static_cast<size_t>(put);
  }
  return true;
}

struct Message {
  std::vector<uint8_t> bytes = std::vector<uint8_t>(4);
  std::vector<int> rights;
  void Write(const void* data, size_t n) {
    if (n == 0) return;
    const uint8_t* b = static_cast<const uint8_t*>(data);
    bytes.insert(bytes.end(), b, b + n);
  }
  template <typename T>
  void Put(const T& v) {
    Write(&v, sizeof(T));
  }
};

bool Send(int sock, Message& m) {
  uint32_t len = static_cast<uint32_t>(m.bytes.size() - 4);
  std::memcpy(m.bytes.data(), &len, 4);
  return WriteExact(sock, m.bytes.data(), m.bytes.size(), &m.rights);
}

bool Receive(int sock, std::vector<uint8_t>* out, std::vector<int>* rights) {
  uint32_t len;
  if (!ReadExact(sock, &len, sizeof(len), rights) || len > (64u << 20)) return false;
  out->resize(len);
  return ReadExact(sock, out->data(), len, rights);
}

struct Reader {
  const uint8_t* p;
  const uint8_t* end;
  bool Read(void* out, size_t n) {
    if (static_cast<size_t>(end - p) < n) return false;
    std::memcpy(out, p, n);
    p += n;
    return true;
  }
  template <typename T>
  bool Get(T* out) {
    return Read(out, sizeof(T));
  }
};

std::string SocketPath() {
  const char* device = getenv("GESHER_BINDER");
  if (device == nullptr || device[0] == '\0') return {};
  const char* tmp = getenv("TMPDIR");
  std::string dir = tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp";
  return dir + "/gesher-binder-" + device + ".sock";
}

int ConnectSocket(const std::string& path) {
  using SocketFn = int (*)(int, int, int);
  static SocketFn socket_fn = host::Resolve<SocketFn>("socket");
  using ConnectFn = int (*)(int, const struct sockaddr*, socklen_t);
  static ConnectFn connect_fn = host::Resolve<ConnectFn>("connect");
  int sock = socket_fn(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0) return -1;
  struct sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) {
    host::close()(sock);
    return -1;
  }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  if (connect_fn(sock, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) < 0) {
    host::close()(sock);
    return -1;
  }
  return sock;
}

// --- the open device ------------------------------------------------------------

struct Allocation {
  uint64_t id;
  size_t offset;
  size_t size;
};
constexpr size_t kMalloced = SIZE_MAX;

struct BinderFile {
  std::string socket_path;
  int proc_sock = -1;
  uint32_t proc_id = 0;
  uint64_t key = 0;
  bool non_block = false;
  pid_t owner = getpid();

  std::mutex mutex;
  uint8_t* map = nullptr;
  size_t map_size = 0;
  std::map<size_t, size_t> free_blocks;
  std::unordered_map<uintptr_t, Allocation> allocations;

  ~BinderFile() {
    if (proc_sock >= 0) host::close()(proc_sock);
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& [ptr, a] : allocations) {
      if (a.offset == kMalloced) free(reinterpret_cast<void*>(ptr));
    }
  }

  uint8_t* Allocate(size_t size, uint64_t id, bool require_mapping = false) {
    size = (size + 7) & ~size_t{7};
    if (size == 0) size = 8;
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it) {
      if (it->second < size) continue;
      size_t offset = it->first;
      size_t rest = it->second - size;
      free_blocks.erase(it);
      if (rest > 0) free_blocks[offset + size] = rest;
      uint8_t* p = map + offset;
      allocations[reinterpret_cast<uintptr_t>(p)] = {id, offset, size};
      return p;
    }
    if (require_mapping) return nullptr;
    uint8_t* p = static_cast<uint8_t*>(malloc(size));
    if (p != nullptr) allocations[reinterpret_cast<uintptr_t>(p)] = {id, kMalloced, size};
    return p;
  }

  uint64_t Free(uintptr_t ptr) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = allocations.find(ptr);
    if (it == allocations.end()) return 0;
    Allocation a = it->second;
    allocations.erase(it);
    if (a.offset == kMalloced) {
      free(reinterpret_cast<void*>(ptr));
      return a.id;
    }
    size_t offset = a.offset;
    size_t size = a.size;
    auto next = free_blocks.lower_bound(offset);
    if (next != free_blocks.end() && next->first == offset + size) {
      size += next->second;
      next = free_blocks.erase(next);
    }
    if (next != free_blocks.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        prev->second += size;
        return a.id;
      }
    }
    free_blocks[offset] = size;
    return a.id;
  }
};

std::mutex files_mutex;
std::unordered_map<int, std::shared_ptr<BinderFile>> files;

std::shared_ptr<BinderFile> Lookup(int fd) {
  std::lock_guard<std::mutex> lock(files_mutex);
  if (files.empty()) return nullptr;
  auto it = files.find(fd);
  return it == files.end() ? nullptr : it->second;
}

// --- per-thread connections -----------------------------------------------------

struct ThreadConnection {
  std::weak_ptr<BinderFile> file;
  BinderFile* key;
  int sock;
};

struct ThreadConnections {
  std::vector<ThreadConnection> list;
  ~ThreadConnections() {
    for (ThreadConnection& c : list) host::close()(c.sock);
  }
};

pthread_key_t connections_key;
std::once_flag connections_once;

ThreadConnections* Connections() {
  std::call_once(connections_once, [] {
    pthread_key_create(&connections_key, [](void* data) {
      delete static_cast<ThreadConnections*>(data);
    });
  });
  auto* conns = static_cast<ThreadConnections*>(pthread_getspecific(connections_key));
  if (conns == nullptr) {
    conns = new ThreadConnections;
    pthread_setspecific(connections_key, conns);
  }
  return conns;
}

int ThreadSocket(const std::shared_ptr<BinderFile>& file) {
  ThreadConnections* conns = Connections();
  if (conns == nullptr) return errno = ENOMEM, -1;
  for (auto it = conns->list.begin(); it != conns->list.end();) {
    if (it->file.expired()) {
      host::close()(it->sock);
      it = conns->list.erase(it);
      continue;
    }
    if (it->key == file.get()) return it->sock;
    ++it;
  }
  int sock = ConnectSocket(file->socket_path);
  if (sock < 0) return errno = EBADF, -1;
  Message hello;
  hello.Put<uint32_t>(wire::kHelloThread);
  hello.Put<uint32_t>(wire::kMagic);
  hello.Put<uint32_t>(wire::kVersion);
  hello.Put<uint32_t>(file->proc_id);
  hello.Put<uint64_t>(file->key);
  hello.Put<uint32_t>(static_cast<uint32_t>(LinuxTid()));
  std::vector<uint8_t> reply;
  int32_t status = -EBADF;
  if (!Send(sock, hello) || !Receive(sock, &reply, nullptr) || reply.size() < 4) {
    host::close()(sock);
    return errno = EBADF, -1;
  }
  std::memcpy(&status, reply.data(), 4);
  if (status != 0) {
    host::close()(sock);
    return errno = -status, -1;
  }
  conns->list.push_back({file, file.get(), sock});
  return sock;
}

void CloseThreadSocket(BinderFile* file) {
  ThreadConnections* conns = Connections();
  if (conns == nullptr) return;
  for (auto it = conns->list.begin(); it != conns->list.end(); ++it) {
    if (it->key == file) {
      host::close()(it->sock);
      conns->list.erase(it);
      return;
    }
  }
}

// --- ioctls ---------------------------------------------------------------------------

template <typename F>
void ForEachFdObject(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size,
                     F f) {
  const uint8_t* offs = static_cast<const uint8_t*>(offsets);
  for (size_t i = 0; i + sizeof(binder_size_t) <= offsets_size; i += sizeof(binder_size_t)) {
    binder_size_t off;
    std::memcpy(&off, offs + i, sizeof(off));
    if (off > data_size || data_size - off < sizeof(binder_fd_object)) continue;
    binder_fd_object obj;
    std::memcpy(&obj, data + off, sizeof(obj));
    if (obj.hdr.type != BINDER_TYPE_FD) continue;
    f(off, obj);
    std::memcpy(data + off, &obj, sizeof(obj));
  }
}

bool SendFds(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size,
             std::vector<wire::FileDescription>* descriptions, Message* message) {
  bool ok = true;
  ForEachFdObject(data, data_size, offsets, offsets_size,
                  [&](uint64_t offset, binder_fd_object& obj) {
    if (!ok) {
      obj.pad_binder = 0;
      return;
    }
    const int fd = static_cast<int>(obj.fd);
    // The fd itself travels (SCM_RIGHTS); pad_binder carries its number for
    // the broker's bookkeeping, and the description its kind. Only
    // host-backed fds travel; anything else goes as 0, which the broker
    // refuses (BR_FAILED_REPLY), as on Win32.
    uint32_t kind = 0;
    if (IsSyncFence(fd)) {
      // A completed fence travels as its signaled pipe end; an unsignaled
      // one cannot be represented yet and fails the transaction.
      struct pollfd pfd{fd, POLLIN, 0};
      using PollFn = int (*)(struct pollfd*, unsigned long, int);
      static PollFn poll_fn = host::Resolve<PollFn>("poll");
      if (poll_fn(&pfd, 1, 0) <= 0 || (pfd.revents & POLLIN) == 0) {
        ok = false;
        obj.pad_binder = 0;
        return;
      }
      kind = wire::kNativeFenceFileDescription;
      obj.pad_flags = wire::kCompletedNativeFenceMetadata;
    } else if (IsSocketFd(fd)) {
      kind = wire::kSocketFileDescription;
      obj.pad_flags = 0;
    } else if (!FdIsHostBacked(fd)) {
      ok = false;
      obj.pad_binder = 0;
      return;
    } else {
      obj.pad_flags = 0;
    }
    obj.pad_binder = static_cast<uint64_t>(fd);
    descriptions->push_back({offset, 0, kind, 0});
    message->rights.push_back(fd);
  });
  return ok;
}

bool ReceiveFds(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size,
                const std::vector<wire::FileDescription>& descriptions,
                const std::vector<int>& rights) {
  bool ok = true;
  size_t next = 0;
  ForEachFdObject(data, data_size, offsets, offsets_size, [&](uint64_t, binder_fd_object& obj) {
    const auto& description = descriptions[next];
    int host_fd = next < rights.size() ? rights[next] : -1;
    ++next;
    int fd = host_fd >= 0 ? AdoptBinderFd(host_fd, description.kind, obj.pad_flags) : -1;
    if (fd < 0) {
      ok = false;
      if (host_fd >= 0) host::close()(host_fd);
    }
    obj.pad_flags = 0;
    if (description.kind == wire::kSocketFileDescription) obj.cookie &= 0xffffffffu;
    obj.pad_binder = 0;
    obj.fd = static_cast<__u32>(fd);
  });
  return ok;
}

void CloseReceivedFds(uint8_t* data, size_t data_size, const void* offsets, size_t offsets_size) {
  ForEachFdObject(data, data_size, offsets, offsets_size, [](uint64_t, binder_fd_object& obj) {
    if (obj.fd != static_cast<__u32>(-1)) close(static_cast<int>(obj.fd));
    obj.fd = static_cast<__u32>(-1);
  });
}

uint32_t BinderUid() {
  const char* uid = getenv("GESHER_BINDER_UID");
  if (uid != nullptr && uid[0] != '\0') return static_cast<uint32_t>(strtoul(uid, nullptr, 10));
  return getuid();
}

bool IsTransactionCommand(uint32_t cmd) {
  return cmd == BC_TRANSACTION || cmd == BC_REPLY || cmd == BC_TRANSACTION_SG ||
         cmd == BC_REPLY_SG;
}

bool CopyUser(void* destination, const void* source, size_t size) {
  if (size == 0) return true;
  uint64_t copied = 0;
  return mach_vm_read_overwrite(mach_task_self(), reinterpret_cast<uint64_t>(source), size,
                                reinterpret_cast<uint64_t>(destination), &copied) == 0 &&
         copied == size;
}

bool CopyToUser(void* destination, const void* source, size_t size) {
  if (size == 0) return true;
  const uintptr_t begin = reinterpret_cast<uintptr_t>(destination);
  if (begin == 0 || size > UINTPTR_MAX - begin) return false;
  const uintptr_t end = begin + size;
  for (uintptr_t at = begin; at < end;) {
    uint64_t address = at;
    uint64_t region_size = 0;
    int info[16] = {};
    uint32_t count = 16;
    mach_port_t object = 0;
    // VM_REGION_BASIC_INFO (1): protection at word 0, max_protection at 1.
    if (mach_vm_region(mach_task_self(), &address, &region_size, 1, info, &count, &object) != 0) {
      return false;
    }
    if ((info[0] & 0x2 /* VM_PROT_WRITE */) == 0) return false;
    const uintptr_t next = static_cast<uintptr_t>(address + region_size);
    if (next <= at) return false;
    at = next;
  }
  std::memcpy(destination, source, size);
  return true;
}

bool BufferResult(int sock, uint32_t operation, uint64_t id, bool accepted = false) {
  Message message;
  message.Put<uint32_t>(operation);
  message.Put(id);
  if (operation == wire::kFinishBuffer) message.Put<uint32_t>(accepted ? 1 : 0);
  std::vector<uint8_t> reply;
  int32_t status = -EBADF;
  return Send(sock, message) && Receive(sock, &reply, nullptr) && reply.size() == sizeof(status) &&
         (std::memcpy(&status, reply.data(), sizeof(status)), status == 0);
}

int WriteRead(const std::shared_ptr<BinderFile>& file, binder_write_read* bwr) {
  int sock = ThreadSocket(file);
  if (sock < 0) return -1;

  Message m;
  m.Put<uint32_t>(wire::kWriteRead);
  uint64_t read_size = bwr->read_size > bwr->read_consumed ? bwr->read_size - bwr->read_consumed : 0;
  m.Put<uint64_t>(read_size);
  m.Put<uint32_t>(bwr->read_consumed == 0 ? 1 : 0);
  m.Put<uint32_t>(file->non_block ? 1 : 0);

  std::vector<size_t> starts;
  if (bwr->write_consumed > bwr->write_size || bwr->write_size > binder_sg::kMaxBytes ||
      bwr->read_consumed > bwr->read_size || bwr->read_size > binder_sg::kMaxBytes) {
    return errno = EINVAL, -1;
  }
  std::vector<uint8_t> command_bytes(static_cast<size_t>(bwr->write_size));
  if (!CopyUser(command_bytes.data(), reinterpret_cast<const void*>(bwr->write_buffer),
                command_bytes.size())) {
    return errno = EFAULT, -1;
  }
  const uint8_t* wbase = command_bytes.data();
  size_t wpos = bwr->write_consumed;
  while (wpos < bwr->write_size) {
    if (bwr->write_size - wpos < 4) return errno = EINVAL, -1;
    starts.push_back(wpos);
    uint32_t cmd;
    std::memcpy(&cmd, wbase + wpos, 4);
    size_t size = _IOC_SIZE(cmd);
    if (bwr->write_size - wpos - 4 < size) return errno = EINVAL, -1;
    const uint8_t* arg = wbase + wpos + 4;
    if (!binder_sg::Range(m.bytes.size() - 4,
                          4 + size + (IsTransactionCommand(cmd) ? sizeof(int32_t) : 0),
                          binder_sg::kMaxBytes)) {
      return errno = EINVAL, -1;
    }
    m.Put(cmd);
    if (IsTransactionCommand(cmd)) {
      binder_transaction_data tr;
      std::memcpy(&tr, arg, sizeof(tr));
      const void* data = reinterpret_cast<const void*>(tr.data.ptr.buffer);
      const void* offsets = reinterpret_cast<const void*>(tr.data.ptr.offsets);
      uint64_t extra_size = 0;
      if (cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG) {
        std::memcpy(&extra_size, arg + sizeof(tr), sizeof(extra_size));
      }
      std::vector<uint8_t> snapshot;
      std::vector<uint64_t> snapshot_offsets;
      std::vector<uint8_t> extra;
      std::vector<wire::FileDescription> descriptions;
      int32_t copy_error = 0;
      if (!binder_sg::Dimensions(tr.data_size, tr.offsets_size, extra_size)) {
        copy_error = EINVAL;
      } else {
        const uint64_t header_end = m.bytes.size() - 4 + size + sizeof(int32_t);
        const uint64_t body_size = tr.data_size + tr.offsets_size + extra_size;
        if (!binder_sg::Range(header_end, body_size, binder_sg::kMaxBytes)) {
          copy_error = EINVAL;
        } else {
          snapshot.resize(static_cast<size_t>(tr.data_size));
          snapshot_offsets.resize(static_cast<size_t>(tr.offsets_size / sizeof(uint64_t)));
          if (!CopyUser(snapshot.data(), data, snapshot.size()) ||
              !CopyUser(snapshot_offsets.data(), offsets, static_cast<size_t>(tr.offsets_size))) {
            copy_error = EFAULT;
          } else {
            bool user_fault = false;
            if (!binder_sg::Capture(&snapshot, snapshot_offsets, static_cast<size_t>(extra_size),
                                    &extra, [&](void* to, const void* from, size_t bytes) {
                                      if (CopyUser(to, from, bytes)) return true;
                                      user_fault = true;
                                      return false;
                                    })) {
              copy_error = user_fault ? EFAULT : EINVAL;
            }
          }
        }
      }
      tr.data.ptr.buffer = 0;
      tr.data.ptr.offsets = 0;
      if (copy_error == 0) {
        size_t count = 0;
        ForEachFdObject(snapshot.data(), snapshot.size(), snapshot_offsets.data(),
                        snapshot_offsets.size() * sizeof(uint64_t),
                        [&](uint64_t, binder_fd_object&) { ++count; });
        if (count > wire::kMaxFileDescriptions ||
            !binder_sg::Range(m.bytes.size() - 4 + size + sizeof(int32_t) + sizeof(uint32_t),
                              snapshot.size() + snapshot_offsets.size() * sizeof(uint64_t) +
                                  extra.size() + count * sizeof(wire::FileDescription),
                              binder_sg::kMaxBytes)) {
          copy_error = EINVAL;
        } else {
          const size_t previous_rights = m.rights.size();
          if (!SendFds(snapshot.data(), snapshot.size(), snapshot_offsets.data(),
                       snapshot_offsets.size() * sizeof(uint64_t), &descriptions, &m)) {
            copy_error = EBADF;
            m.rights.resize(previous_rights);
          }
        }
      }
      m.Put(tr);
      if (size > sizeof(tr)) m.Write(arg + sizeof(tr), size - sizeof(tr));
      m.Put(copy_error);
      if (copy_error == 0) {
        m.Put<uint32_t>(static_cast<uint32_t>(descriptions.size()));
        m.Write(snapshot.data(), snapshot.size());
        m.Write(snapshot_offsets.data(), snapshot_offsets.size() * sizeof(uint64_t));
        m.Write(extra.data(), extra.size());
        m.Write(descriptions.data(), descriptions.size() * sizeof(wire::FileDescription));
      }
    } else if (cmd == BC_FREE_BUFFER) {
      binder_uintptr_t ptr;
      std::memcpy(&ptr, arg, sizeof(ptr));
      m.Put<uint64_t>(file->Free(ptr));
    } else {
      m.Write(arg, size);
    }
    wpos += 4 + size;
  }

  if (m.bytes.size() - 4 > binder_sg::kMaxBytes) return errno = EINVAL, -1;

  std::vector<uint8_t> reply;
  std::vector<int> rights;
  if (!Send(sock, m) || !Receive(sock, &reply, &rights)) {
    for (int fd : rights) host::close()(fd);
    CloseThreadSocket(file.get());
    return errno = EBADF, -1;
  }
  auto close_rights_from = [&](size_t index) {
    for (size_t i = index; i < rights.size(); ++i) {
      if (rights[i] >= 0) host::close()(rights[i]);
    }
  };
  size_t rights_used = 0;
  Reader r{reply.data(), reply.data() + reply.size()};
  int32_t status;
  uint32_t consumed;
  if (!r.Get(&status) || !r.Get(&consumed)) {
    close_rights_from(0);
    CloseThreadSocket(file.get());
    return errno = EBADF, -1;
  }
  bwr->write_consumed = consumed >= starts.size() ? bwr->write_size : starts[consumed];
  if (status < 0) {
    close_rights_from(0);
    if (status == -EBADF) CloseThreadSocket(file.get());
    bwr->read_consumed = 0;
    return errno = -status, -1;
  }

  size_t rpos = bwr->read_consumed;
  auto publish = [&](const void* bytes, size_t length) {
    if (!binder_sg::Range(rpos, length, bwr->read_size) ||
        bwr->read_buffer > UINTPTR_MAX - rpos) {
      return false;
    }
    return CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(bwr->read_buffer + rpos)),
                      bytes, length);
  };
  while (r.p < r.end) {
    uint32_t cmd;
    if (!r.Get(&cmd)) {
      close_rights_from(rights_used);
      CloseThreadSocket(file.get());
      return errno = EBADF, -1;
    }
    size_t size = _IOC_SIZE(cmd);
    if (!binder_sg::Range(rpos, 4 + size, bwr->read_size)) {
      close_rights_from(rights_used);
      CloseThreadSocket(file.get());
      return errno = EFAULT, -1;
    }
    std::vector<uint8_t> command(4 + size);
    std::memcpy(command.data(), &cmd, 4);
    if (cmd == BR_TRANSACTION || cmd == BR_REPLY) {
      binder_transaction_data tr;
      uint64_t id;
      if (!r.Get(&tr) || !r.Get(&id)) {
        close_rights_from(rights_used);
        CloseThreadSocket(file.get());
        return errno = EBADF, -1;
      }
      auto abandon = [&](uint8_t* block, bool claimed, int error) {
        if (block != nullptr) {
          if (claimed) {
            CloseReceivedFds(block, static_cast<size_t>(tr.data_size),
                             block + ((tr.data_size + 7) & ~uint64_t{7}),
                             static_cast<size_t>(tr.offsets_size));
          }
          file->Free(reinterpret_cast<uintptr_t>(block));
        }
        if (!BufferResult(sock, wire::kFinishBuffer, id, false)) CloseThreadSocket(file.get());
        bwr->read_consumed = rpos;
        errno = error;
        return -1;
      };
      uint64_t extra_size;
      uint32_t description_count;
      if (!r.Get(&extra_size) || !r.Get(&description_count) ||
          !binder_sg::Dimensions(tr.data_size, tr.offsets_size, extra_size) ||
          description_count > tr.offsets_size / sizeof(uint64_t) ||
          description_count > wire::kMaxFileDescriptions) {
        close_rights_from(rights_used);
        return abandon(nullptr, false, EBADF);
      }
      size_t data_size = static_cast<size_t>(tr.data_size);
      size_t aligned = (data_size + 7) & ~size_t{7};
      const size_t offsets_size = static_cast<size_t>(tr.offsets_size);
      const size_t extra_offset = aligned + offsets_size;
      const uint64_t wire_bytes = tr.data_size + tr.offsets_size + extra_size +
                                  static_cast<uint64_t>(description_count) *
                                      sizeof(wire::FileDescription);
      if (wire_bytes > static_cast<uint64_t>(r.end - r.p)) {
        close_rights_from(rights_used);
        return abandon(nullptr, false, EBADF);
      }
      const uint8_t* data = r.p;
      const uint8_t* offsets = data + data_size;
      const uint8_t* extra = offsets + offsets_size;
      std::vector<wire::FileDescription> descriptions(description_count);
      if (!descriptions.empty()) {
        std::memcpy(descriptions.data(), extra + static_cast<size_t>(extra_size),
                    descriptions.size() * sizeof(wire::FileDescription));
      }
      r.p += static_cast<size_t>(wire_bytes);
      binder_sg::Layout layout;
      if (!binder_sg::WireLayout(data, data_size, offsets, offsets_size,
                                 static_cast<size_t>(extra_size), &layout) ||
          !wire::ValidFileDescriptions(data, data_size, offsets, offsets_size, descriptions)) {
        close_rights_from(rights_used);
        return abandon(nullptr, false, EBADF);
      }
      uint8_t* block = file->Allocate(extra_offset + static_cast<size_t>(extra_size), id,
                                      !layout.pointers.empty());
      if (block == nullptr) {
        close_rights_from(rights_used);
        return abandon(nullptr, false, ENOMEM);
      }
      if (data_size != 0) std::memcpy(block, data, data_size);
      if (offsets_size != 0) std::memcpy(block + aligned, offsets, offsets_size);
      if (extra_size != 0) {
        std::memcpy(block + extra_offset, extra, static_cast<size_t>(extra_size));
      }
      binder_sg::Rebase(block, block + extra_offset, layout);
      if (!BufferResult(sock, wire::kClaimBuffer, id)) {
        close_rights_from(rights_used);
        return abandon(block, false, EBADF);
      }
      std::vector<int> transaction_rights;
      for (uint32_t i = 0; i < description_count; ++i) {
        transaction_rights.push_back(rights_used < rights.size() ? rights[rights_used++] : -1);
      }
      if (!ReceiveFds(block, data_size, block + aligned, tr.offsets_size, descriptions,
                      transaction_rights)) {
        return abandon(block, true, EMFILE);
      }
      tr.data.ptr.buffer = reinterpret_cast<binder_uintptr_t>(block);
      tr.data.ptr.offsets = reinterpret_cast<binder_uintptr_t>(block + aligned);
      std::memcpy(command.data() + 4, &tr, sizeof(tr));
      if (!publish(command.data(), command.size())) return abandon(block, true, EFAULT);
      rpos += command.size();
      bwr->read_consumed = rpos;
      if (!BufferResult(sock, wire::kFinishBuffer, id, true)) {
        CloseThreadSocket(file.get());
        return errno = EBADF, -1;
      }
      continue;
    } else if (!r.Read(command.data() + 4, size)) {
      close_rights_from(rights_used);
      CloseThreadSocket(file.get());
      return errno = EBADF, -1;
    }
    if (!publish(command.data(), command.size())) {
      close_rights_from(rights_used);
      CloseThreadSocket(file.get());
      return errno = EFAULT, -1;
    }
    rpos += 4 + size;
    bwr->read_consumed = rpos;
  }
  close_rights_from(rights_used);
  bwr->read_consumed = rpos;
  return 0;
}

int Forward(const std::shared_ptr<BinderFile>& file, uint32_t request, void* arg, size_t in,
            size_t out) {
  int sock = ThreadSocket(file);
  if (sock < 0) return -1;
  Message m;
  m.Put<uint32_t>(wire::kIoctl);
  m.Put<uint32_t>(request);
  if (in > 0) m.Write(arg, in);
  std::vector<uint8_t> reply;
  if (!Send(sock, m) || !Receive(sock, &reply, nullptr) || reply.size() < 4) {
    return errno = EBADF, -1;
  }
  int32_t status;
  std::memcpy(&status, reply.data(), 4);
  if (status < 0) return errno = -status, -1;
  if (out > 0 && reply.size() >= 4 + out) std::memcpy(arg, reply.data() + 4, out);
  return 0;
}

}  // namespace

bool BinderDeviceExists() {
  std::string path = SocketPath();
  if (path.empty()) return false;
  struct stat st;
  return host::stat()(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

int OpenBinder(int flags) {
  std::string path = SocketPath();
  if (path.empty()) return errno = ENOENT, -1;
  int sock = ConnectSocket(path);
  if (sock < 0) return errno = ENOENT, -1;
  auto file = std::make_shared<BinderFile>();
  file->socket_path = path;
  file->proc_sock = sock;
  file->non_block = (flags & O_NONBLOCK) != 0;
  Message hello;
  hello.Put<uint32_t>(wire::kHelloProc);
  hello.Put<uint32_t>(wire::kMagic);
  hello.Put<uint32_t>(wire::kVersion);
  hello.Put<uint32_t>(static_cast<uint32_t>(getpid()));
  hello.Put<uint32_t>(BinderUid());
  std::vector<uint8_t> reply;
  if (!Send(sock, hello) || !Receive(sock, &reply, nullptr)) return errno = EIO, -1;
  Reader r{reply.data(), reply.data() + reply.size()};
  int32_t status;
  if (!r.Get(&status) || status != 0 || !r.Get(&file->proc_id) || !r.Get(&file->key)) {
    return errno = EIO, -1;
  }
  // The guest fd is a host /dev/null descriptor used as the token; the fd
  // layer routes binder operations by the files table.
  using OpenFn = int (*)(const char*, int, ...);
  static OpenFn open_fn = host::Resolve<OpenFn>("open");
  int fd = open_fn("/dev/null", O_RDWR);
  if (fd < 0) return -1;
  RegisterOfd(fd, O_RDWR);
  std::lock_guard<std::mutex> lock(files_mutex);
  files[fd] = std::move(file);
  return fd;
}

bool IsBinderFd(int fd) { return Lookup(fd) != nullptr; }

bool BinderFdOwnedHere(int fd) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  return file != nullptr && file->owner == getpid();
}

void SetBinderMapping(int fd, void* addr, size_t size) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  if (file == nullptr || file->owner != getpid()) return;
  std::lock_guard<std::mutex> lock(file->mutex);
  if (file->map != nullptr) return;
  file->map = static_cast<uint8_t*>(addr);
  file->map_size = size;
  file->free_blocks.clear();
  file->free_blocks[0] = size;
}

bool BinderIoctl(int fd, unsigned long request, void* arg, int* result) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  if (file == nullptr) return false;
  if (file->owner != getpid()) {
    errno = EINVAL;
    *result = -1;
    return true;
  }
  uint32_t req = static_cast<uint32_t>(request);
  switch (req) {
    case BINDER_WRITE_READ:
      *result = WriteRead(file, static_cast<binder_write_read*>(arg));
      break;
    case BINDER_VERSION:
      static_cast<binder_version*>(arg)->protocol_version = BINDER_CURRENT_PROTOCOL_VERSION;
      *result = 0;
      break;
    case BINDER_SET_MAX_THREADS:
      *result = Forward(file, req, arg, sizeof(uint32_t), 0);
      break;
    case BINDER_SET_CONTEXT_MGR:
      *result = Forward(file, req, arg, 0, 0);
      break;
    case BINDER_SET_CONTEXT_MGR_EXT:
      *result = Forward(file, req, arg, sizeof(flat_binder_object), 0);
      break;
    case BINDER_GET_NODE_INFO_FOR_REF:
      *result = Forward(file, req, arg, sizeof(binder_node_info_for_ref),
                        sizeof(binder_node_info_for_ref));
      break;
    case BINDER_THREAD_EXIT:
      *result = Forward(file, req, arg, 0, 0);
      CloseThreadSocket(file.get());
      break;
    case BINDER_ENABLE_ONEWAY_SPAM_DETECTION:
    case BINDER_SET_IDLE_TIMEOUT:
    case BINDER_SET_IDLE_PRIORITY:
      *result = 0;
      break;
    case BINDER_GET_EXTENDED_ERROR: {
      binder_extended_error* ee = static_cast<binder_extended_error*>(arg);
      ee->id = 0;
      ee->command = BR_OK;
      ee->param = 0;
      *result = 0;
      break;
    }
    default:
      errno = EINVAL;
      *result = -1;
      break;
  }
  return true;
}

bool ForgetBinder(int fd) {
  std::shared_ptr<BinderFile> file;
  {
    std::lock_guard<std::mutex> lock(files_mutex);
    if (files.empty()) return false;
    auto it = files.find(fd);
    if (it == files.end()) return false;
    file = std::move(it->second);
    files.erase(it);
  }
  return true;
}

void DupBinder(int fd, int fd2) {
  std::shared_ptr<BinderFile> file = Lookup(fd);
  if (file == nullptr) return;
  std::lock_guard<std::mutex> lock(files_mutex);
  files[fd2] = std::move(file);
}

void BinderForkLock() { files_mutex.lock(); }
void BinderForkUnlock() { files_mutex.unlock(); }

}  // namespace gesher
