// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// binderd's Darwin platform layer (binderd_platform.h): Unix-socket
// transport with SCM_RIGHTS fd passing, peer-pid identity, and the socket
// listener. The ADR 0088 descriptor broker is unnecessary here: Darwin
// AF_UNIX sockets pass fds natively, so socket_darwin never speaks the
// rights protocol and ServeRights refuses it.
//
// Fd flow for a transaction: the client's fds arrive as SCM_RIGHTS on the
// write message, one per file description in offset order.
// BindTransactionFds validates that alignment and stores each broker-owned
// fd in its description. Translation then duplicates twice per object
// (DuplicateRemoteHandle): the first duplicate is the delivery fd, sent to
// the receiver with the delivery message; the second is the staging fd the
// broker keeps until finish/abort, and the bound fd closes with it. The
// receiver adopts the delivery fd as its own, so finish/abort closing
// staging cannot close a descriptor the receiver has freed and reused —
// the same ownership split as Win32's DuplicateHandle staging.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <deque>
#include <string>
#include <vector>

#include <linux/android/binder.h>

#include "../posix/src/binder_sg.h"
#include "binderd_platform.h"

// Darwin <sys/un.h> values, spelled out so the file also parses where the
// host headers differ.
#ifndef SOL_LOCAL
#define SOL_LOCAL 0
#endif
#ifndef LOCAL_PEERPID
#define LOCAL_PEERPID 0x002
#endif
extern "C" int getpeereid(int, uid_t*, gid_t*);

namespace {

namespace wire = gesher::binder_wire;

constexpr uint32_t kMaxMessage = 64u << 20;

// Per-connection-thread fd state (each ServeThread loop runs on its own
// thread, and translation/delivery for a message happen on it).
thread_local std::vector<int> g_in_fds;    // received with the current message
thread_local size_t g_in_cursor = 0;       // next unbound received fd
thread_local std::deque<int> g_bound;      // bound fds awaiting translation
thread_local int g_pending = -1;           // bound fd whose staging dup is next
thread_local std::vector<int> g_out_fds;   // delivery fds for the next reply

void CloseFds(std::vector<int>* fds) {
  for (int fd : *fds) {
    if (fd >= 0) close(fd);
  }
  fds->clear();
}

// Reads exactly n bytes, collecting any SCM_RIGHTS fds into g_in_fds.
bool ReadExact(int sock, void* buf, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (n > 0) {
    struct iovec iov{p, n};
    char control[CMSG_SPACE(sizeof(int) * 64)];
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    ssize_t got = recvmsg(sock, &msg, 0);
    if (got <= 0) return false;
    if (msg.msg_controllen >= CMSG_LEN(sizeof(int))) {
      for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
           cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
          size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
          const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
          for (size_t i = 0; i < count; ++i) g_in_fds.push_back(fds[i]);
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
      memcpy(CMSG_DATA(cmsg), rights->data(), sizeof(int) * rights->size());
    }
    ssize_t put = sendmsg(sock, &msg, 0);
    if (put <= 0) return false;
    first = false;
    p += put;
    n -= static_cast<size_t>(put);
  }
  return true;
}

// The FD objects of a transaction body, in offset order.
std::vector<uint64_t> FdObjectOffsets(const uint8_t* data, size_t data_size,
                                      const uint64_t* offsets, size_t offsets_count) {
  std::vector<uint64_t> out;
  for (size_t i = 0; i < offsets_count; ++i) {
    uint64_t off = offsets[i];
    if (!gesher::binder_sg::Range(off, sizeof(binder_fd_object), data_size)) continue;
    binder_fd_object object;
    memcpy(&object, data + off, sizeof(object));
    if (object.hdr.type == BINDER_TYPE_FD) out.push_back(off);
  }
  return out;
}

int g_listener = -1;

}  // namespace

bool ReadMessage(ConnHandle conn, std::vector<uint8_t>* msg) {
  CloseFds(&g_in_fds);
  g_in_cursor = 0;
  uint32_t len;
  if (!ReadExact(static_cast<int>(conn), &len, sizeof(len)) || len > kMaxMessage) return false;
  msg->resize(len);
  return ReadExact(static_cast<int>(conn), msg->data(), len);
}

bool WriteMessage(ConnHandle conn, WireReply& out) {
  uint32_t len = static_cast<uint32_t>(out.bytes.size() - sizeof(uint32_t));
  memcpy(out.bytes.data(), &len, sizeof(len));
  bool ok = WriteExact(static_cast<int>(conn), out.bytes.data(), out.bytes.size(), &g_out_fds);
  // Sent or not, the broker's delivery copies do not outlive the attempt:
  // on success the receiver owns its duplicates; on failure the connection
  // is closing and the buffers release through CloseRemoteHandle, which
  // tolerates the already-closed (zeroed at NoteDelivered) values.
  CloseFds(&g_out_fds);
  return ok;
}

void FlushConn(ConnHandle) {}

void CloseConn(ConnHandle conn) { close(static_cast<int>(conn)); }

uint64_t RandomKey() {
  uint64_t key = 0;
  arc4random_buf(&key, sizeof(key));
  return key;
}

bool AcceptClient(ConnHandle conn, uint32_t pid, uint32_t uid) {
  int sock = static_cast<int>(conn);
  pid_t peer = -1;
  socklen_t size = sizeof(peer);
  if (getsockopt(sock, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) != 0 || peer <= 0 ||
      static_cast<uint32_t>(peer) != pid) {
    Log("rejected a client: claimed pid %u uid %u, peer pid %d", pid, uid, static_cast<int>(peer));
    return false;
  }
  if (uid < 10000) {
    // System UIDs (SYSTEM_UID 1000 and every other below
    // FIRST_APPLICATION_UID) belong to Gesher's system processes, which run
    // as binderd's own macOS user; an app process cannot claim one.
    uid_t euid = 0;
    gid_t egid = 0;
    if (getpeereid(sock, &euid, &egid) != 0 || euid != geteuid()) {
      Log("rejected a client claiming system uid %u from pid %u", uid, pid);
      return false;
    }
  }
  return true;
}

uint64_t DuplicateRemoteHandle(int, int, uint64_t handle) {
  if (handle == 0) return 0;
  if (g_pending >= 0 && handle == static_cast<uint64_t>(g_pending)) {
    // The staging duplicate: the bound fd closes with it.
    int staging = dup(g_pending);
    close(g_pending);
    g_pending = -1;
    return staging >= 0 ? static_cast<uint64_t>(staging) : 0;
  }
  if (g_bound.empty()) return 0;
  int bound = g_bound.front();
  g_bound.pop_front();
  int delivery = dup(bound);
  if (delivery < 0) {
    close(bound);
    return 0;
  }
  g_pending = bound;
  return static_cast<uint64_t>(delivery);
}

void CloseRemoteHandle(int, uint64_t handle) {
  if (handle == 0) return;
  close(static_cast<int>(handle));
  if (static_cast<int>(handle) == g_pending) g_pending = -1;
}

void BindTransactionFds(uint8_t* data, size_t data_size, const uint64_t* offsets,
                        size_t offsets_count,
                        std::vector<wire::FileDescription>* descriptions) {
  std::vector<uint64_t> fd_offsets = FdObjectOffsets(data, data_size, offsets, offsets_count);
  bool aligned = fd_offsets.size() == descriptions->size() &&
                 g_in_fds.size() - g_in_cursor >= descriptions->size();
  if (aligned) {
    for (size_t i = 0; i < fd_offsets.size(); ++i) {
      if ((*descriptions)[i].object_offset != fd_offsets[i]) aligned = false;
    }
  }
  if (!aligned) {
    // The descriptions do not line up with the fds that arrived: refuse
    // every FD object (pad_binder 0 fails translation) rather than deliver
    // a wrong fd, and drop the message's remaining fds.
    Log("fd descriptions do not match the received fds; refusing the transaction");
    for (uint64_t off : fd_offsets) {
      binder_fd_object object;
      memcpy(&object, data + off, sizeof(object));
      object.pad_binder = 0;
      memcpy(data + off, &object, sizeof(object));
    }
    for (auto& description : *descriptions) description.shared_handle = 0;
    for (size_t i = g_in_cursor; i < g_in_fds.size(); ++i) close(g_in_fds[i]);
    g_in_cursor = g_in_fds.size();
    return;
  }
  for (size_t i = 0; i < descriptions->size(); ++i) {
    (*descriptions)[i].shared_handle = static_cast<uint64_t>(g_in_fds[g_in_cursor + i]);
  }
  g_in_cursor += descriptions->size();
}

void BeginTranslation(const std::vector<wire::FileDescription>& descriptions) {
  g_bound.clear();
  g_pending = -1;
  for (const auto& description : descriptions) {
    if (description.shared_handle != 0) {
      g_bound.push_back(static_cast<int>(description.shared_handle));
    }
  }
}

void EndTranslation() {
  // Whatever a failed translation left untranslated closes here; translated
  // objects already closed their bound fds with the staging duplicate.
  for (int fd : g_bound) close(fd);
  g_bound.clear();
  if (g_pending >= 0) {
    close(g_pending);
    g_pending = -1;
  }
}

void NoteDelivered(uint8_t* data, size_t data_size, const uint64_t* offsets,
                   size_t offsets_count) {
  for (uint64_t off : FdObjectOffsets(data, data_size, offsets, offsets_count)) {
    binder_fd_object object;
    memcpy(&object, data + off, sizeof(object));
    int delivery = static_cast<int>(object.pad_binder);
    if (delivery <= 0) {
      // Unreachable after a successful translation; keep the fd count
      // aligned with the descriptions so framing cannot desync.
      Log("delivered fd object without a delivery fd");
      delivery = open("/dev/null", O_RDONLY);
    }
    g_out_fds.push_back(delivery);
    object.pad_binder = 0;
    memcpy(data + off, &object, sizeof(object));
  }
}

void ServeRights(ConnHandle conn, In in) {
  uint32_t version;
  WireReply hello;
  hello.Put<int32_t>(in.Get(&version) && version == wire::kRightsVersion ? -ENOSYS : -EINVAL);
  WriteMessage(conn, hello);
}

int ListenerInit(const std::string& device) {
  const char* tmpdir = getenv("TMPDIR");
  std::string path = std::string(tmpdir != nullptr && tmpdir[0] != '\0' ? tmpdir : "/tmp") +
                     "/gesher-binder-" + device + ".sock";
  if (path.size() >= sizeof(sockaddr_un::sun_path)) {
    Log("socket path too long: %s", path.c_str());
    return 1;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path.data(), path.size());
  g_listener = socket(AF_UNIX, SOCK_STREAM, 0);
  if (g_listener < 0) {
    Log("socket failed: %s", strerror(errno));
    return 1;
  }
  if (bind(g_listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    if (errno != EADDRINUSE) {
      Log("bind %s failed: %s", path.c_str(), strerror(errno));
      return 1;
    }
    // A live binderd answers a connect; a stale socket file refuses.
    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    bool served = probe >= 0 &&
                  connect(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    if (probe >= 0) close(probe);
    if (served) {
      Log("device %s is already served", device.c_str());
      return 2;
    }
    unlink(path.c_str());
    if (bind(g_listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      Log("bind %s failed: %s", path.c_str(), strerror(errno));
      return 1;
    }
  }
  if (listen(g_listener, 128) != 0) {
    Log("listen failed: %s", strerror(errno));
    return 1;
  }
  Log("serving device %s", device.c_str());
  fflush(stderr);
  return 0;
}

ConnHandle AcceptConn() {
  for (;;) {
    int conn = accept(g_listener, nullptr, nullptr);
    if (conn >= 0) return conn;
    if (errno == EINTR || errno == ECONNABORTED) continue;
    Log("accept failed: %s", strerror(errno));
    return kInvalidConn;
  }
}
