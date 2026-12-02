// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// binderd's Win32 platform layer (binderd_platform.h): named-pipe
// transport, DuplicateHandle fd passing, ADR 0090 AppContainer identity,
// the ADR 0088 descriptor broker, and the pipe listener. Moved verbatim
// from binderd.cc when the Darwin platform landed; behavior unchanged.
#include <windows.h>
#include <bcrypt.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "../framework/app_container.h"
#include "binderd_platform.h"

namespace {

// The alias lives inside the anonymous namespace on purpose: only this
// translation unit's helpers use it, and the platform functions below
// stay at file scope as binderd_platform.h declares them.
namespace wire = gesher::binder_wire;

HANDLE FromConn(ConnHandle conn) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(conn)); }
ConnHandle ToConn(HANDLE pipe) { return static_cast<ConnHandle>(reinterpret_cast<intptr_t>(pipe)); }

bool g_sandbox = false;

bool ReadExact(HANDLE pipe, void* buf, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (n > 0) {
    DWORD got = 0;
    DWORD want = n > 0x10000000 ? 0x10000000 : static_cast<DWORD>(n);
    if (!ReadFile(pipe, p, want, &got, nullptr) || got == 0) return false;
    p += got;
    n -= got;
  }
  return true;
}

bool WriteExact(HANDLE pipe, const void* buf, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  while (n > 0) {
    DWORD put = 0;
    DWORD want = n > 0x10000000 ? 0x10000000 : static_cast<DWORD>(n);
    if (!WriteFile(pipe, p, want, &put, nullptr) || put == 0) return false;
    p += put;
    n -= put;
  }
  return true;
}

constexpr uint32_t kMaxMessage = 64u << 20;

}  // namespace

bool ReadMessage(ConnHandle conn, std::vector<uint8_t>* msg) {
  HANDLE pipe = FromConn(conn);
  uint32_t len;
  if (!ReadExact(pipe, &len, sizeof(len)) || len > kMaxMessage) return false;
  msg->resize(len);
  return ReadExact(pipe, msg->data(), len);
}

bool WriteMessage(ConnHandle conn, WireReply& out) {
  HANDLE pipe = FromConn(conn);
  uint32_t len = static_cast<uint32_t>(out.bytes.size() - sizeof(uint32_t));
  memcpy(out.bytes.data(), &len, sizeof(len));
  return WriteExact(pipe, out.bytes.data(), out.bytes.size());
}

uint64_t RandomKey() {
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  uint64_t x = static_cast<uint64_t>(counter.QuadPart) ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
               reinterpret_cast<uintptr_t>(&counter);
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  return x;
}

// Whether the client of `pipe` is restricted (GESHER_SANDBOX=appcontainer, ADR 0090):
// in an AppContainer, or below Medium integrity. The pipe's Low label admits both,
// and neither may speak for the system. Its token, not its hello, says so: the
// pipe impersonates the sender of the last message read. A token that cannot be
// read counts as restricted.
namespace {

bool ClientIsRestricted(HANDLE pipe) {
  if (!ImpersonateNamedPipeClient(pipe)) return true;
  HANDLE token = nullptr;
  BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
  RevertToSelf();
  if (!opened) return true;
  DWORD contained = 1, size = 0;
  bool restricted =
      !GetTokenInformation(token, TokenIsAppContainer, &contained, sizeof(contained), &size) ||
      contained != 0;
  if (!restricted) {
    alignas(TOKEN_MANDATORY_LABEL) BYTE label[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    if (!GetTokenInformation(token, TokenIntegrityLevel, label, sizeof(label), &size)) {
      restricted = true;
    } else {
      PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)->Label.Sid;
      UCHAR count = *GetSidSubAuthorityCount(sid);
      restricted = count == 0 || *GetSidSubAuthority(sid, count - 1) < SECURITY_MANDATORY_MEDIUM_RID;
    }
  }
  CloseHandle(token);
  return restricted;
}

}  // namespace

void FlushConn(ConnHandle conn) { FlushFileBuffers(FromConn(conn)); }

void CloseConn(ConnHandle conn) {
  HANDLE pipe = FromConn(conn);
  DisconnectNamedPipe(pipe);
  CloseHandle(pipe);
}

bool AcceptClient(ConnHandle conn, uint32_t pid, uint32_t uid) {
  HANDLE pipe = FromConn(conn);
  if (!g_sandbox || !ClientIsRestricted(pipe)) return true;
  // A first step of kernel-verified identity (ADR 0090, milestone M2 completes it):
  // a restricted process is an app, at its own pid. It cannot claim a system UID
  // (SYSTEM_UID 1000 and every other below FIRST_APPLICATION_UID) or another pid.
  ULONG actual = 0;
  bool known = GetNamedPipeClientProcessId(pipe, &actual) != FALSE;
  if (uid < 10000 || !known || actual != pid) {
    Log("rejected a restricted client: claimed pid %u uid %u, actual pid %lu", pid, uid,
        actual);
    return false;
  }
  return true;
}

// A handle of another process, for a BINDER_TYPE_FD object: duplicated from
// the sender into the receiver (0 if that fails), or closed in its process.
uint64_t DuplicateRemoteHandle(int from_pid, int to_pid, uint64_t handle) {
  if (handle == 0) return 0;
  HANDLE from = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(from_pid));
  HANDLE to = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(to_pid));
  HANDLE dup = nullptr;
  bool ok = from != nullptr && to != nullptr &&
            DuplicateHandle(from, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), to,
                            &dup, 0, FALSE, DUPLICATE_SAME_ACCESS);
  if (!ok) Log("DuplicateHandle from pid %d to pid %d failed: %lu", from_pid, to_pid, GetLastError());
  if (from != nullptr) CloseHandle(from);
  if (to != nullptr) CloseHandle(to);
  return ok ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dup)) : 0;
}

void CloseRemoteHandle(int pid, uint64_t handle) {
  if (handle == 0) return;
  HANDLE p = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(pid));
  if (p == nullptr) return;
  DuplicateHandle(p, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), nullptr, nullptr,
                  0, FALSE, DUPLICATE_CLOSE_SOURCE);
  CloseHandle(p);
}

// Win32 carries handles in the descriptions themselves; nothing to bind.
void BindTransactionFds(uint8_t*, size_t, const uint64_t*, size_t,
                        std::vector<wire::FileDescription>*) {}
void BeginTranslation(const std::vector<wire::FileDescription>&) {}
void EndTranslation() {}
void NoteDelivered(uint8_t*, size_t, const uint64_t*, size_t) {}

// --- the descriptor broker (ADR 0088 section 3) --------------------------------------
//
// SCM_RIGHTS on Gesher's AF_UNIX socketpairs. A deposited group of
// descriptors is a set of handles this process owns (duplicated from the
// sender), with each descriptor's metadata. It leaves when a receiver claims
// it (by token: datagram pairs carry the token in the message), takes it from
// its stream connection's queue once it has read the bytes sent with it (the
// group's position, binder_wire.h), or the sender cancels it. As on Linux,
// descriptors in flight outlive their sender.

struct RightsEntry {
  HANDLE handle;
  uint64_t metadata;
  HANDLE shared;
  uint32_t kind;
};

namespace {

struct RightsGroup {
  uint64_t token[2] = {};
  uint64_t queue = 0;  // 0: claimed by token only
  uint64_t position = 0;  // a queued group's: where its bytes begin
  std::vector<RightsEntry> entries;
};

std::mutex g_rights_lock;
std::map<std::pair<uint64_t, uint64_t>, std::shared_ptr<RightsGroup>> g_rights_groups;
std::map<uint64_t, std::deque<std::shared_ptr<RightsGroup>>> g_rights_queues;
uint32_t g_rights_in_flight = 0;
volatile LONG64* g_rights_doorbell = nullptr;  // wire::kRightsDoorbellSlots values

// Publishes the lowest position waiting for the receiving port of `queue`
// (binder_wire.h's doorbell); g_rights_lock held. Every queue of that port
// counts: the doorbell is per port.
void RefreshDoorbell(uint64_t queue) {
  if (g_rights_doorbell == nullptr || queue == 0) return;
  const uint64_t port = (queue >> 16) & 0xffff;
  uint64_t lowest = UINT64_MAX;
  for (auto it = g_rights_queues.lower_bound(port << 16);
       it != g_rights_queues.end() && (it->first >> 16) == port; ++it) {
    for (const auto& group : it->second) lowest = std::min(lowest, group->position);
  }
  InterlockedExchange64(&g_rights_doorbell[port],
                        lowest == UINT64_MAX ? 0 : static_cast<LONG64>(lowest + 1));
}

// g_rights_lock held.
void CloseRightsGroup(RightsGroup* group) {
  for (const RightsEntry& e : group->entries) {
    CloseHandle(e.handle);
    if (e.shared) CloseHandle(e.shared);
  }
  g_rights_in_flight -= static_cast<uint32_t>(group->entries.size());
  group->entries.clear();
}

// Delivers new handles in the caller's process; g_rights_lock held. Normal
// receives consume the group even if delivery fails. MSG_PEEK keeps it queued.
void DeliverRights(HANDLE to, RightsGroup* group, WireReply* reply, bool consume = true) {
  const DWORD options = DUPLICATE_SAME_ACCESS | (consume ? DUPLICATE_CLOSE_SOURCE : 0);
  for (const RightsEntry& e : group->entries) {
    HANDLE out = nullptr, shared = nullptr;
    bool ok = DuplicateHandle(GetCurrentProcess(), e.handle, to, &out, 0, FALSE, options);
    if (e.shared && !DuplicateHandle(GetCurrentProcess(), e.shared, to, &shared, 0, FALSE, options))
      ok = false;
    if (!ok) {
      Log("rights: DuplicateHandle into the receiver failed: %lu", GetLastError());
      if (out) DuplicateHandle(to, out, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      if (shared) DuplicateHandle(to, shared, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      out = shared = nullptr;
    }
    reply->Put<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out)));
    reply->Put<uint64_t>(e.metadata);
    reply->Put<uint64_t>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shared)));
    reply->Put<uint32_t>(e.kind);
  }
  if (consume) {
    g_rights_in_flight -= static_cast<uint32_t>(group->entries.size());
    group->entries.clear();
  }
}

}  // namespace

void ServeRights(ConnHandle conn, In in) {
  HANDLE pipe = FromConn(conn);
  uint32_t version;
  ULONG client_pid = 0;
  HANDLE client = nullptr;
  if (in.Get(&version) && version == wire::kRightsVersion &&
      GetNamedPipeClientProcessId(pipe, &client_pid)) {
    client = OpenProcess(PROCESS_DUP_HANDLE, FALSE, client_pid);
  }
  WireReply hello;
  hello.Put<int32_t>(client != nullptr ? 0 : -ESRCH);
  if (!WriteMessage(ToConn(pipe), hello) || client == nullptr) {
    if (client != nullptr) CloseHandle(client);
    return;
  }
  std::vector<uint8_t> msg;
  while (ReadMessage(ToConn(pipe), &msg)) {
    In req{msg.data(), msg.data() + msg.size()};
    uint32_t op;
    if (!req.Get(&op)) break;
    WireReply reply;
    if (op == wire::kRightsDeposit) {
      uint64_t queue, position;
      uint32_t count;
      if (!req.Get(&queue) || !req.Get(&position) || !req.Get(&count) || count == 0 ||
          count > wire::kRightsMaxPerMessage) {
        break;
      }
      auto group = std::make_shared<RightsGroup>();
      group->queue = queue;
      group->position = position;
      int32_t status = 0;
      for (uint32_t i = 0; i < count; ++i) {
        uint64_t handle, metadata, shared_handle;
        uint32_t kind;
        if (!req.Get(&handle) || !req.Get(&metadata) || !req.Get(&shared_handle) || !req.Get(&kind) ||
            handle == 0 || handle > UINTPTR_MAX || shared_handle > UINTPTR_MAX ||
            (kind == wire::kSocketFileDescription
              ? shared_handle != 0 || (metadata & 1) == 0
              : kind == wire::kNativeFenceFileDescription
              ? shared_handle != 0 || metadata != wire::kCompletedNativeFenceMetadata
              : kind > 2 || shared_handle == 0 || metadata != 0)) {
          status = -EINVAL;
          break;
        }
        HANDLE own = nullptr, shared = nullptr;
        if (!DuplicateHandle(client, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)),
                             GetCurrentProcess(), &own, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
          Log("rights: DuplicateHandle from pid %lu failed: %lu", client_pid, GetLastError());
          status = -EBADF;
          break;
        }
        if (shared_handle && !DuplicateHandle(client,
              reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared_handle)), GetCurrentProcess(),
              &shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
          CloseHandle(own);
          status = -EBADF;
          break;
        }
        group->entries.push_back({own, metadata, shared, kind});
      }
      if (status == 0 &&
          !BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(group->token),
                                          sizeof(group->token),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        status = -EIO;
      }
      {
        std::lock_guard<std::mutex> lock(g_rights_lock);
        g_rights_in_flight += static_cast<uint32_t>(group->entries.size());
        if (status == 0 && g_rights_in_flight > wire::kRightsMaxInFlight) status = -ETOOMANYREFS;
        if (status != 0) {
          CloseRightsGroup(group.get());
        } else {
          g_rights_groups[{group->token[0], group->token[1]}] = group;
          if (queue != 0) {
            g_rights_queues[queue].push_back(group);
            RefreshDoorbell(queue);
          }
        }
      }
      TRACE("rights: pid %lu deposited %u descriptor(s), queue %llx at %llu: %d", client_pid,
            count, (unsigned long long)queue, (unsigned long long)position, status);
      reply.Put<int32_t>(status);
      reply.Put<uint64_t>(status == 0 ? group->token[0] : 0);
      reply.Put<uint64_t>(status == 0 ? group->token[1] : 0);
    } else if (op == wire::kRightsClaim || op == wire::kRightsCancel || op == wire::kRightsPeek) {
      const bool peek = op == wire::kRightsPeek;
      uint64_t token[2];
      if (!req.Get(&token[0]) || !req.Get(&token[1])) break;
      std::lock_guard<std::mutex> lock(g_rights_lock);
      auto it = g_rights_groups.find({token[0], token[1]});
      std::shared_ptr<RightsGroup> group;
      if (it != g_rights_groups.end()) {
        group = it->second;
        if (group->queue != 0) {
          // A queued group leaves by its queue (take) or its sender's cancel.
          auto q = g_rights_queues.find(group->queue);
          bool queued = false;
          if (q != g_rights_queues.end()) {
            auto at = std::find(q->second.begin(), q->second.end(), group);
            if (at != q->second.end() && op == wire::kRightsCancel) {
              q->second.erase(at);
              if (q->second.empty()) g_rights_queues.erase(q);
              RefreshDoorbell(group->queue);
              queued = true;
            }
          }
          if (!queued) group = nullptr;
        }
        if (group != nullptr && !peek) g_rights_groups.erase(it);
      }
      if (group == nullptr) {
        reply.Put<int32_t>(-ENOENT);
        if (op != wire::kRightsCancel) reply.Put<uint32_t>(0);
      } else if (op == wire::kRightsCancel) {
        CloseRightsGroup(group.get());
        reply.Put<int32_t>(0);
      } else {
        reply.Put<int32_t>(0);
        reply.Put<uint32_t>(static_cast<uint32_t>(group->entries.size()));
        DeliverRights(client, group.get(), &reply, !peek);
      }
    } else if (op == wire::kRightsTake) {
      uint64_t queue, limit;
      if (!req.Get(&queue) || queue == 0 || !req.Get(&limit)) break;
      std::lock_guard<std::mutex> lock(g_rights_lock);
      // The groups whose bytes the receiver has begun to read; the others
      // stay queued, in order.
      std::deque<std::shared_ptr<RightsGroup>> groups;
      auto it = g_rights_queues.find(queue);
      if (it != g_rights_queues.end()) {
        std::deque<std::shared_ptr<RightsGroup>> waiting;
        for (auto& group : it->second) {
          (group->position < limit ? groups : waiting).push_back(std::move(group));
        }
        if (waiting.empty()) g_rights_queues.erase(it);
        else it->second.swap(waiting);
        RefreshDoorbell(queue);
      }
      uint32_t count = 0;
      for (const auto& group : groups) count += static_cast<uint32_t>(group->entries.size());
      reply.Put<int32_t>(0);
      reply.Put<uint32_t>(count);
      for (const auto& group : groups) {
        g_rights_groups.erase({group->token[0], group->token[1]});
        DeliverRights(client, group.get(), &reply);
      }
    } else {
      break;
    }
    if (!WriteMessage(ToConn(pipe), reply)) break;
  }
  CloseHandle(client);
}

// --- listener ------------------------------------------------------------------

namespace {

std::wstring g_pipe_name;
SECURITY_ATTRIBUTES g_pipe_security{sizeof(g_pipe_security), nullptr, FALSE};
HANDLE g_pending_pipe = INVALID_HANDLE_VALUE;
bool g_first_pipe = true;

HANDLE CreatePipeInstance() {
  return CreateNamedPipeW(
      g_pipe_name.c_str(), PIPE_ACCESS_DUPLEX | (g_first_pipe ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      PIPE_UNLIMITED_INSTANCES, 1 << 16, 1 << 16, 0,
      g_sandbox ? &g_pipe_security : nullptr);
}

}  // namespace

int ListenerInit(const std::string& device) {
  g_pipe_name = wire::kPipePrefix;
  for (char c : device) g_pipe_name += static_cast<wchar_t>(static_cast<unsigned char>(c));

  // The descriptor broker's doorbell and the stream positions (binder_wire.h),
  // which live as long as the broker does. The positions are the processes'
  // own; the broker only keeps the section.
  std::wstring doorbell = wire::kRightsDoorbellPrefix;
  std::wstring positions = wire::kStreamPositionsPrefix;
  for (char c : device) {
    doorbell += static_cast<wchar_t>(static_cast<unsigned char>(c));
    positions += static_cast<wchar_t>(static_cast<unsigned char>(c));
  }
  constexpr DWORD kDoorbellBytes = wire::kRightsDoorbellSlots * sizeof(LONG64);
  HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      kDoorbellBytes, doorbell.c_str());
  if (section != nullptr) {
    g_rights_doorbell = static_cast<volatile LONG64*>(
        MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kDoorbellBytes));
  }
  HANDLE positions_section = CreateFileMappingW(
      INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
      wire::kRightsDoorbellSlots * sizeof(wire::StreamPositions), positions.c_str());
  if (g_rights_doorbell == nullptr || positions_section == nullptr) {
    Log("descriptor broker doorbell or stream positions unavailable: %lu", GetLastError());
  }

  // GESHER_SANDBOX=appcontainer (ADR 0090): an explicit descriptor that admits the
  // app processes' AppContainers through the binder-client capability and a Low
  // label, and nothing else beyond this user and SYSTEM. Otherwise the default.
  g_sandbox = gesher::appcontainer::Enabled();
  if (g_sandbox) {
    DWORD error = gesher::appcontainer::BinderPipeSecurity(&g_pipe_security.lpSecurityDescriptor);
    if (error != ERROR_SUCCESS) {
      Log("GESHER_SANDBOX=appcontainer: no pipe security descriptor: %lu", error);
      return 1;
    }
  }

  g_pending_pipe = CreatePipeInstance();
  if (g_pending_pipe == INVALID_HANDLE_VALUE) {
    DWORD error = GetLastError();
    if (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY) {
      Log("device %s is already served", device.c_str());
      return 2;
    }
    Log("CreateNamedPipe failed: %lu", error);
    return 1;
  }
  g_first_pipe = false;
  // Logged once the pipe exists: a first write to stderr can be slow, and
  // clients wait for the pipe, not for the log.
  if (g_sandbox) Log("GESHER_SANDBOX=appcontainer: app processes run in AppContainers (experimental)");
  Log("serving device %s", device.c_str());
  fflush(stderr);
  return 0;
}

ConnHandle AcceptConn() {
  for (;;) {
    if (g_pending_pipe == INVALID_HANDLE_VALUE) {
      g_pending_pipe = CreatePipeInstance();
      if (g_pending_pipe == INVALID_HANDLE_VALUE) {
        Log("CreateNamedPipe failed: %lu", GetLastError());
        return kInvalidConn;
      }
    }
    HANDLE pipe = g_pending_pipe;
    g_pending_pipe = INVALID_HANDLE_VALUE;
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      continue;
    }
    return static_cast<ConnHandle>(reinterpret_cast<intptr_t>(pipe));
  }
}
