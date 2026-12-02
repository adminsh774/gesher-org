// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// The platform seam of binderd (compat/binder/binderd.cc): the broker core
// (processes, threads, nodes, refs, transactions, following
// drivers/android/binder.c's rules) is platform-neutral; everything that
// touches the host's IPC, handle/fd passing, client identity or listener
// lives behind these functions, implemented in binderd_win32.cc (named
// pipes, DuplicateHandle, AppContainer identity, the ADR 0088 descriptor
// broker) and binderd_darwin.cc (Unix sockets, SCM_RIGHTS, peer-pid
// identity; the descriptor broker is unnecessary because Darwin sockets
// pass fds natively).
#pragma once

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "../posix/src/binder_wire.h"

// A client connection: a named-pipe HANDLE on Win32, a socket fd on Darwin.
using ConnHandle = intptr_t;
constexpr ConnHandle kInvalidConn = -1;

inline void Log(const char* format, ...) {
  va_list args;
  va_start(args, format);
  fprintf(stderr, "binderd: ");
  vfprintf(stderr, format, args);
  fputc('\n', stderr);
  va_end(args);
}

extern bool g_binderd_trace;
#define TRACE(...)                  \
  do {                              \
    if (g_binderd_trace) Log(__VA_ARGS__);  \
  } while (0)

struct In {
  const uint8_t* p;
  const uint8_t* end;
  bool Read(void* out, size_t n) {
    if (n == 0) return true;
    if (static_cast<size_t>(end - p) < n) return false;
    memcpy(out, p, n);
    p += n;
    return true;
  }
  template <typename T>
  bool Get(T* out) {
    return Read(out, sizeof(T));
  }
};

struct Out {
  std::vector<uint8_t> bytes;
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

// Complete replies own the length prefix. Reserve room for the small
// status/handshake headers in one allocation.
struct WireReply : Out {
  WireReply() {
    bytes.reserve(32);
    bytes.resize(sizeof(uint32_t));
  }
};

// Framed messages: a 4-byte length prefix, then the payload. On Darwin the
// fds a message carries ride as SCM_RIGHTS ancillary data on its first
// chunk; ReadMessage collects them for BindTransactionFds, and WriteMessage
// attaches the fds NoteDelivered collected, closing the broker's copies
// once they are sent.
bool ReadMessage(ConnHandle conn, std::vector<uint8_t>* msg);
bool WriteMessage(ConnHandle conn, WireReply& out);
void FlushConn(ConnHandle conn);
void CloseConn(ConnHandle conn);

uint64_t RandomKey();

// Whether the client on `conn` may speak for (pid, uid): kernel-verified
// identity. Win32: the ADR 0090 sandbox rule (a restricted client is an
// app at its own pid and cannot claim a system UID or another pid);
// unrestricted clients are taken at their word. Darwin: the peer pid must
// match the claimed pid, and a system UID (< 10000) requires the peer to
// run as binderd's own user. Logs the reason on refusal.
bool AcceptClient(ConnHandle conn, uint32_t pid, uint32_t uid);

// A handle of another process, for a BINDER_TYPE_FD object: duplicated from
// the sender into the receiver (0 if that fails), or closed in its process.
// On Darwin the broker holds the sender's fds (bound by BindTransactionFds)
// and duplicates its own: the first duplicate of an object is the delivery
// fd (sent to the receiver by WriteMessage), the second is the staging fd
// the broker keeps until finish/abort; the bound fd closes with the second.
uint64_t DuplicateRemoteHandle(int from_pid, int to_pid, uint64_t handle);
void CloseRemoteHandle(int pid, uint64_t handle);

// Binds the fds that arrived with the current message to a transaction's
// file descriptions (Darwin: descriptions[i] takes the i-th received fd,
// in offset order; a count or offset mismatch zeroes every FD object so
// the transaction fails). Win32: no-op (handles travel in the descriptions
// themselves).
void BindTransactionFds(uint8_t* data, size_t data_size, const uint64_t* offsets,
                        size_t offsets_count,
                        std::vector<gesher::binder_wire::FileDescription>* descriptions);

// Translation bracketing (Darwin: builds the bound-fd queue
// DuplicateRemoteHandle draws from, and closes whatever a failed
// translation left untranslated). Win32: no-ops.
void BeginTranslation(const std::vector<gesher::binder_wire::FileDescription>& descriptions);
void EndTranslation();

// A buffer's transaction was just serialized into a reply (Darwin:
// collects its delivery fds for WriteMessage and zeroes them in the
// broker's copy, so finish/release cannot close a transferred fd twice).
// Win32: no-op.
void NoteDelivered(uint8_t* data, size_t data_size, const uint64_t* offsets,
                   size_t offsets_count);

// The descriptor broker connection (ADR 0088 section 3): Win32 serves
// SCM_RIGHTS deposits for Gesher's AF_UNIX socketpairs; Darwin refuses
// (native SCM_RIGHTS makes it unnecessary, and no Darwin client asks).
void ServeRights(ConnHandle conn, In in);

// Listener setup and accept. ListenerInit returns 0 on success, 2 when
// another binderd already serves the device, 1 on other failure; it logs
// "serving device <device>" once clients can connect. AcceptConn blocks
// and returns kInvalidConn on a fatal listener error.
int ListenerInit(const std::string& device);
ConnHandle AcceptConn();
