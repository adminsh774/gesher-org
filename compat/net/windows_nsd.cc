// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Windows DNS-SD browse transport. Windows callbacks enqueue owned values only;
// Java pulls them on its own thread. No JNI call runs on a DNS client callback.
#ifndef UNICODE
#define UNICODE
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windns.h>
#include <iphlpapi.h>
#include <gesher/builtin_library.h>
#include <gesher/inet.h>
#include <jni.h>
#include <nativehelper/jni_macros.h>
#include "nsd_browse_records.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
using BrowseFn = DNS_STATUS(WINAPI*)(PMDNS_QUERY_REQUEST, PMDNS_QUERY_HANDLE);
using CancelFn = DNS_STATUS(WINAPI*)(PMDNS_QUERY_HANDLE);
using FreeFn = VOID(WINAPI*)(PVOID, DNS_FREE_TYPE);

struct Api {
  HMODULE dll = LoadLibraryExW(L"dnsapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  BrowseFn browse = dll ? reinterpret_cast<BrowseFn>(GetProcAddress(dll, "DnsStartMulticastQuery")) : nullptr;
  CancelFn cancel = dll ? reinterpret_cast<CancelFn>(GetProcAddress(dll, "DnsStopMulticastQuery")) : nullptr;
  FreeFn free = dll ? reinterpret_cast<FreeFn>(GetProcAddress(dll, "DnsFree")) : nullptr;
  bool supported() const { return browse && cancel && free; }
  // Process lifetime: outstanding DNS callbacks may still refer to this DLL.
};
Api& api() { static Api* a = new Api; return *a; }

struct Event {
  DWORD status;
  std::wstring name;
  DWORD ttl;
  int64_t service_ttl = -1;
  bool goodbye = false;
  WORD type = DNS_TYPE_PTR;
  ULONGLONG received = GetTickCount64();
};
std::atomic<size_t>& live_queries() { static auto* count = new std::atomic<size_t>(0); return *count; }
std::atomic<uint64_t>& base_goodbyes() { static auto* count = new std::atomic<uint64_t>(0); return *count; }
std::atomic<DWORD>& last_ptr_ttl() { static auto* ttl = new std::atomic<DWORD>(0); return *ttl; }
struct Diagnostics {
  std::atomic<uint64_t> callbacks{0}, records{0}, membership{0}, errors{0};
  std::atomic<DWORD> last_status{0};
};
Diagnostics& diagnostics() { static auto* counters = new Diagnostics; return *counters; }
struct WireQuery {
  MDNS_QUERY_REQUEST request{};
  MDNS_QUERY_HANDLE handle{};
  bool active = false;
  bool retired = false;
};
struct Browse {
  explicit Browse(size_t slots) : slots(slots) { live_queries() += slots; }
  ~Browse() { live_queries() -= slots; }
  const size_t slots;
  std::mutex lock;
  std::condition_variable changed;
  std::wstring query;
  std::wstring base_query;
  WireQuery primary;
  WireQuery base;
  std::deque<Event> events;
  bool cancel_requested = false;
  bool base_starting = false;
  bool terminal = false;
  bool overflow = false;
};
struct Registry {
  std::mutex lock;
  std::map<uintptr_t, std::shared_ptr<Browse>> entries;
  uintptr_t next_id = 1;
};
// Keep only the empty registry shell for process lifetime: DNS callbacks may
// race with CRT static destructors at process shutdown. Individual operations
// are erased after DnsStopMulticastQuery succeeds and entered callbacks release
// their shared owners. The Java listener is never stored here.
Registry& state() { static Registry* value = new Registry; return *value; }
constexpr size_t kMaxEvents = 1024;
constexpr size_t kMaxQueries = 512;

using gesher::nsd::same_dns_name;

bool instance_of_type(const wchar_t* name, const std::wstring& type) {
  size_t length = wcslen(name);
  if (length && name[length - 1] == L'.') --length;
  return length > type.size() + 1 && name[length - type.size() - 1] == L'.' &&
      same_dns_name(name + length - type.size(), type.c_str());
}

std::shared_ptr<Browse> find(uintptr_t id) {
  std::lock_guard<std::mutex> guard(state().lock);
  auto it = state().entries.find(id);
  return it == state().entries.end() ? nullptr : it->second;
}

// The context is a monotonically allocated integer, never a freed memory address.
// A callback racing with Java's release either holds its own shared_ptr through
// its complete invocation or sees an absent id. In the latter case the callback
// never dereferences the handle supplied by Windows (intentionally unused below).
// Stop success does not prove entered callbacks have returned: their shared
// owners keep the request and handle storage alive until each invocation returns.
void queue_records(PVOID context, PDNS_QUERY_RESULT result, bool companion) {
  auto op = find(reinterpret_cast<uintptr_t>(context));
  DWORD status = result ? result->QueryStatus : ERROR_INVALID_DATA;
  auto* records = result ? result->pQueryRecords : nullptr;
  ++diagnostics().callbacks;
  diagnostics().last_status = status;
  if (status != ERROR_SUCCESS) ++diagnostics().errors;
  if (op) {
    std::lock_guard<std::mutex> guard(op->lock);
    const auto& wire = companion ? op->base : op->primary;
    if (!op->terminal && !wire.retired) {
      if (status == ERROR_CANCELLED && op->cancel_requested) {
        // Windows promises no final cancellation callback for this API.
      } else if (status != ERROR_SUCCESS) {
        // ERROR_CANCELLED in the queue is a private transport token emitted
        // only by cancel() after a successful DnsStopMulticastQuery call.
        if (status == ERROR_CANCELLED) status = ERROR_OPERATION_ABORTED;
        if (op->events.size() < kMaxEvents) op->events.push_back({status, {}, 0});
        else op->overflow = true;
      } else {
        for (auto* record = records; record; record = record->pNext) {
          ++diagnostics().records;
          if ((record->wType != DNS_TYPE_PTR && record->wType != DNS_TYPE_SRV) || !record->pName) continue;
          if (companion && record->wType != DNS_TYPE_PTR) continue;
          // The request is Unicode. Reject unexpected encodings rather than
          // reinterpret char pointers as WCHAR records.
          if (record->Flags.S.CharSet != DnsCharSetUnicode) {
            if (op->events.size() < kMaxEvents) op->events.push_back({ERROR_INVALID_DATA, {}, 0});
            else op->overflow = true;
            continue;
          }
          if (record->wType == DNS_TYPE_SRV) {
            if (!instance_of_type(record->pName, op->base_query)) continue;
            if (op->events.size() >= kMaxEvents) { op->overflow = true; break; }
            DWORD ttl = record->Flags.S.Delete ? 0 : record->dwTtl;
            op->events.push_back({ERROR_SUCCESS, record->pName, ttl, ttl, ttl == 0, DNS_TYPE_SRV});
            continue;
          }
          if (!record->Data.PTR.pNameHost) continue;
          const auto observation = gesher::nsd::classify_ptr(record->pName, op->query,
              op->base_query, record->Flags.S.Delete || record->dwTtl == 0, companion);
          if (observation == gesher::nsd::PtrObservation::Ignore) continue;
          const bool base_goodbye = observation == gesher::nsd::PtrObservation::Goodbye;
          if (base_goodbye) ++base_goodbyes();
          if (!record->Flags.S.Delete && record->dwTtl > 0) last_ptr_ttl() = record->dwTtl;
          if (op->events.size() >= kMaxEvents) {
            op->overflow = true;
            break;
          }
          int64_t service_ttl = -1;
          bool goodbye = base_goodbye;
          bool base_loss_in_batch = false;
          for (auto* extra = records; extra; extra = extra->pNext) {
            if (extra->wType == DNS_TYPE_SRV && extra->pName &&
                extra->Flags.S.CharSet == DnsCharSetUnicode &&
                same_dns_name(extra->pName, record->Data.PTR.pNameHost)) {
              service_ttl = extra->Flags.S.Delete ? 0 : extra->dwTtl;
              if (service_ttl == 0) goodbye = true;
            } else if (!base_goodbye && op->slots == 2 &&
                extra->wType == DNS_TYPE_PTR && extra->pName &&
                extra->Data.PTR.pNameHost && extra->Flags.S.CharSet == DnsCharSetUnicode &&
                same_dns_name(extra->pName, op->base_query.c_str()) &&
                same_dns_name(extra->Data.PTR.pNameHost, record->Data.PTR.pNameHost) &&
                (extra->Flags.S.Delete || extra->dwTtl == 0)) {
              base_loss_in_batch = true;
            }
          }
          // The companion owns base PTR loss. A subtype PTR paired with that
          // loss cannot start or refresh membership from the same packet.
          if (base_loss_in_batch) continue;
          if (!base_goodbye) ++diagnostics().membership;
          op->events.push_back({ERROR_SUCCESS, record->Data.PTR.pNameHost,
                               record->Flags.S.Delete ? 0 : record->dwTtl, service_ttl, goodbye});
        }
      }
      op->changed.notify_all();
    }
  }
  if (records) api().free(records, DnsFreeRecordList);
}

void WINAPI on_browse(PVOID context, PMDNS_QUERY_HANDLE, PDNS_QUERY_RESULT result) {
  queue_records(context, result, false);
}
void WINAPI on_base_loss(PVOID context, PMDNS_QUERY_HANDLE, PDNS_QUERY_RESULT result) {
  // Both callbacks append under the same Browse mutex. A base deletion and
  // subtype PTR therefore reach Java in the native FIFO's observation order.
  queue_records(context, result, true);
}

void prepare(WireQuery& wire, const std::wstring& query, ULONG index, uintptr_t id,
             PMDNS_QUERY_CALLBACK callback) {
  wire.request.Version = DNS_QUERY_REQUEST_VERSION1;
  wire.request.InterfaceIndex = index;
  wire.request.Query = query.c_str();
  wire.request.QueryType = DNS_TYPE_PTR;
  wire.request.QueryOptions = DNS_QUERY_STANDARD;
  wire.request.pQueryCallback = callback;
  wire.request.pQueryContext = reinterpret_cast<void*>(id);
}

void throw_error(JNIEnv* env, const char* type, const char* message) {
  jclass c = env->FindClass(type);
  if (c) { env->ThrowNew(c, message); env->DeleteLocalRef(c); }
}
bool internet(JNIEnv* env) {
  if (gesher_inet_allowed()) return true;
  throw_error(env, "java/lang/SecurityException", "NsdService requires android.permission.INTERNET");
  return false;
}

jboolean supported(JNIEnv* env, jclass) {
  return internet(env) && api().supported();
}
jintArray interfaces(JNIEnv* env, jclass) {
  if (!internet(env)) return nullptr;
  ULONG bytes = 16384;
  std::vector<unsigned char> buffer(bytes);
  DWORD status;
  for (;;) {
    status = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
        GAA_FLAG_SKIP_DNS_SERVER, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &bytes);
    if (status != ERROR_BUFFER_OVERFLOW) break;
    buffer.resize(bytes);
  }
  if (status != ERROR_SUCCESS && status != ERROR_NO_DATA) {
    throw_error(env, "java/io/IOException", "Cannot enumerate DNS-SD interfaces");
    return nullptr;
  }
  std::vector<jint> indices;
  if (status == ERROR_SUCCESS) {
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next) {
      if (a->OperStatus != IfOperStatusUp || (a->Flags & IP_ADAPTER_NO_MULTICAST) ||
          a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || !a->FirstUnicastAddress) continue;
      ULONG index = a->IfIndex ? a->IfIndex : a->Ipv6IfIndex;
      if (index && index <= 0x7fffff9bUL) indices.push_back(static_cast<jint>(index));
    }
  }
  auto out = env->NewIntArray(static_cast<jsize>(indices.size()));
  if (out && !indices.empty()) env->SetIntArrayRegion(out, 0, indices.size(), indices.data());
  return out;
}

jlong start(JNIEnv* env, jclass, jstring query, jint index) {
  if (!internet(env)) return -ERROR_ACCESS_DENIED;
  if (!api().supported()) return -ERROR_NOT_SUPPORTED;
  if (!query || index <= 0) return -ERROR_INVALID_PARAMETER;
  const jchar* chars = env->GetStringChars(query, nullptr);
  if (!chars) return -ERROR_NOT_ENOUGH_MEMORY;
  std::wstring name(reinterpret_cast<const wchar_t*>(chars), env->GetStringLength(query));
  env->ReleaseStringChars(query, chars);
  if (name.find(L'\0') != std::wstring::npos) return -ERROR_INVALID_PARAMETER;
  const auto subtype = name.find(L"._sub.");
  size_t slots = subtype == std::wstring::npos ? 1 : 2;
  std::shared_ptr<Browse> op;
  uintptr_t id;
  {
    std::lock_guard<std::mutex> guard(state().lock);
    // Count stopped requests still leased by entered callbacks and operations
    // retained after native Stop failures. Listener reuse cannot evade this cap.
    if (live_queries() > kMaxQueries - slots || state().next_id == 0 ||
        state().next_id > static_cast<uintptr_t>(INT64_MAX)) return -ERROR_TOO_MANY_CMDS;
    op = std::make_shared<Browse>(slots);
    id = state().next_id++;
    state().entries.emplace(id, op);
  }
  op->query = std::move(name);
  op->base_query = subtype == std::wstring::npos ? op->query : op->query.substr(subtype + 6);
  prepare(op->primary, op->query, static_cast<ULONG>(index), id, on_browse);
  last_ptr_ttl() = 0;
  DWORD status = api().browse(&op->primary.request, &op->primary.handle);
  if (status != ERROR_SUCCESS) {
    std::lock_guard<std::mutex> guard(state().lock);
    state().entries.erase(id);
    return -static_cast<jlong>(status);
  }
  {
    std::lock_guard<std::mutex> guard(op->lock);
    op->primary.active = true;
  }
  return static_cast<jlong>(id);
}

jint attach_base_loss(JNIEnv* env, jclass, jlong id) {
  if (!internet(env)) return ERROR_ACCESS_DENIED;
  auto op = find(static_cast<uintptr_t>(id));
  if (!op) return ERROR_INVALID_HANDLE;
  {
    std::lock_guard<std::mutex> guard(op->lock);
    if (op->slots != 2 || op->terminal || !op->primary.active) return ERROR_INVALID_PARAMETER;
    if (op->cancel_requested || op->base_starting || op->base.active) return ERROR_BUSY;
    op->base_starting = true;
    prepare(op->base, op->base_query, op->primary.request.InterfaceIndex,
            static_cast<uintptr_t>(id), on_base_loss);
  }
  DWORD status = api().browse(&op->base.request, &op->base.handle);
  {
    std::lock_guard<std::mutex> guard(op->lock);
    op->base.active = status == ERROR_SUCCESS;
    op->base_starting = false;
  }
  return static_cast<jint>(status);
}

jobjectArray poll(JNIEnv* env, jclass, jlong id, jint timeout) {
  auto op = find(static_cast<uintptr_t>(id));
  if (!op) return nullptr;
  std::deque<Event> events;
  {
    std::unique_lock<std::mutex> guard(op->lock);
    if (op->events.empty() && !op->overflow) {
      op->changed.wait_for(guard, std::chrono::milliseconds(timeout < 0 ? 0 : timeout),
                          [&] { return !op->events.empty() || op->overflow; });
    }
    events.swap(op->events);
    if (op->overflow) {
      events.push_back({ERROR_NOT_ENOUGH_MEMORY, {}, 0});
      op->overflow = false;
    }
  }
  if (events.empty()) return nullptr;
  jclass strings = env->FindClass("java/lang/String");
  if (!strings) return nullptr;
  jobjectArray out = env->NewObjectArray(events.size() * 7, strings, nullptr);
  env->DeleteLocalRef(strings);
  if (!out) return nullptr;
  jsize i = 0;
  for (const auto& event : events) {
    for (const auto& value : {std::to_wstring(event.status), event.name, std::to_wstring(event.ttl),
                              std::to_wstring(GetTickCount64() - event.received),
                              std::to_wstring(event.service_ttl),
                              std::to_wstring(event.goodbye ? 1 : 0), std::to_wstring(event.type)}) {
      auto str = env->NewString(reinterpret_cast<const jchar*>(value.data()), value.size());
      if (!str) return nullptr;
      env->SetObjectArrayElement(out, i++, str);
      env->DeleteLocalRef(str);
      if (env->ExceptionCheck()) return nullptr;
    }
  }
  return out;
}
jint cancel(JNIEnv*, jclass, jlong id) {
  auto op = find(static_cast<uintptr_t>(id));
  if (!op) return ERROR_INVALID_HANDLE;
  bool primary, base;
  {
    std::lock_guard<std::mutex> guard(op->lock);
    if (op->terminal) return ERROR_SUCCESS;
    if (op->cancel_requested || op->base_starting) return ERROR_BUSY;
    op->cancel_requested = true;
    primary = op->primary.active;
    base = op->base.active;
  }
  // A synchronous callback is allowed; never hold op->lock across the API.
  DWORD primary_status = primary ? api().cancel(&op->primary.handle) : ERROR_SUCCESS;
  DWORD base_status = base ? api().cancel(&op->base.handle) : ERROR_SUCCESS;
  {
    std::lock_guard<std::mutex> guard(op->lock);
    if (primary && primary_status == ERROR_SUCCESS) {
      op->primary.active = false;
      op->primary.retired = true;
    }
    if (base && base_status == ERROR_SUCCESS) {
      op->base.active = false;
      op->base.retired = true;
    }
    if (op->primary.active || op->base.active) {
      op->cancel_requested = false;
    } else {
      op->terminal = true;
      op->events.clear();
      op->overflow = false;
      op->events.push_back({ERROR_CANCELLED, {}, 0});
      op->changed.notify_all();
    }
  }
  return static_cast<jint>(primary_status != ERROR_SUCCESS ? primary_status : base_status);
}
jboolean release(JNIEnv*, jclass, jlong id) {
  std::lock_guard<std::mutex> registry_guard(state().lock);
  auto it = state().entries.find(static_cast<uintptr_t>(id));
  if (it == state().entries.end()) return true;
  // Keep an owner until after the guard releases the operation mutex.
  auto keep = it->second;
  std::lock_guard<std::mutex> guard(keep->lock);
  if (!keep->terminal) return false;
  state().entries.erase(it);
  return true;
}
jint active(JNIEnv*, jclass) {
  return static_cast<jint>(live_queries().load());
}
jlong goodbyes(JNIEnv*, jclass) { return static_cast<jlong>(base_goodbyes().load()); }
jlong ptr_ttl(JNIEnv*, jclass) { return static_cast<jlong>(last_ptr_ttl().load()); }
jlongArray diagnostic_snapshot(JNIEnv* env, jclass) {
  const jlong values[] = {static_cast<jlong>(diagnostics().callbacks.load()),
      static_cast<jlong>(diagnostics().records.load()),
      static_cast<jlong>(diagnostics().membership.load()),
      static_cast<jlong>(base_goodbyes().load()),
      static_cast<jlong>(diagnostics().errors.load()),
      static_cast<jlong>(diagnostics().last_status.load())};
  auto out = env->NewLongArray(6);
  if (out) env->SetLongArrayRegion(out, 0, 6, values);
  return out;
}
// --- mDNS sockets for resolution -------------------------------------------------
// Windows' DNS-SD resolve API returns TXT strings as UTF-16, which cannot carry
// Android's arbitrary TXT bytes. Resolution therefore reads real responses itself,
// without listening on UDP 5353: each socket is bound to an ephemeral port, sends
// its multicast questions with the QU bit (RFC 6762 section 5.4), and responders
// answer it with unicast to that port. Windows Firewall admits a unicast response
// to a multicast query from the same socket, so no inbound rule is involved, and
// Windows' own responder keeps every datagram sent to port 5353. A receive
// allowlist confines each socket to the interface it queries. Each socket is used
// by exactly one Java worker thread.
struct MdnsSocket {
  SOCKET socket;
  int family;
  ULONG index;
};
struct MdnsSockets {
  std::mutex lock;
  std::map<uintptr_t, MdnsSocket> entries;
  uintptr_t next_id = 1;
};
MdnsSockets& mdns_sockets() { static auto* value = new MdnsSockets; return *value; }
constexpr size_t kMaxSockets = 512;

bool lookup_socket(jlong id, MdnsSocket* out) {
  std::lock_guard<std::mutex> guard(mdns_sockets().lock);
  auto it = mdns_sockets().entries.find(static_cast<uintptr_t>(id));
  if (it == mdns_sockets().entries.end()) return false;
  *out = it->second;
  return true;
}

// gesher-base defines socket, bind, setsockopt, sendto, recvfrom, select and
// inet_pton itself with Linux's types (compat/posix/src/socket.cc). An import
// library member of a Winsock function of the same name defines both names and
// would collide with those, so these sockets use the WSA* functions and look up
// bind and setsockopt in ws2_32.dll, as compat/posix/src/winsock.cc does.
struct MdnsWinsock {
  decltype(&::bind) bind = nullptr;
  decltype(&::setsockopt) setsockopt = nullptr;
  decltype(&::getsockopt) getsockopt = nullptr;
};
const MdnsWinsock& winsock() {
  static const MdnsWinsock api = [] {
    MdnsWinsock a;
    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (ws2 == nullptr) ws2 = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (ws2 != nullptr) {
      a.bind = reinterpret_cast<decltype(a.bind)>(reinterpret_cast<void*>(GetProcAddress(ws2, "bind")));
      a.setsockopt = reinterpret_cast<decltype(a.setsockopt)>(
          reinterpret_cast<void*>(GetProcAddress(ws2, "setsockopt")));
      a.getsockopt = reinterpret_cast<decltype(a.getsockopt)>(
          reinterpret_cast<void*>(GetProcAddress(ws2, "getsockopt")));
    }
    return a;
  }();
  return api;
}
constexpr USHORT kMdnsPort = 0xE914;  // 5353 in network byte order
constexpr ULONG kMdnsGroup4 = 0xFB0000E0;  // 224.0.0.251 in network byte order
constexpr unsigned char kMdnsGroup6[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb};
ULONG network_order(ULONG value) { return __builtin_bswap32(value); }

jlong mdns_open(JNIEnv* env, jclass, jint index, jint family) {
  if (!internet(env)) return -ERROR_ACCESS_DENIED;
  if (index <= 0 || (family != 4 && family != 6)) return -ERROR_INVALID_PARAMETER;
  {
    std::lock_guard<std::mutex> guard(mdns_sockets().lock);
    if (mdns_sockets().entries.size() >= kMaxSockets) return -WSAEMFILE;
  }
  const MdnsWinsock& ws = winsock();
  if (ws.bind == nullptr || ws.setsockopt == nullptr) return -ERROR_NOT_SUPPORTED;
  WSADATA data;
  int started = WSAStartup(MAKEWORD(2, 2), &data);
  if (started != 0) return -static_cast<jlong>(started);
  SOCKET s = WSASocketW(family == 4 ? AF_INET : AF_INET6, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0,
                        WSA_FLAG_NO_HANDLE_INHERIT);
  if (s == INVALID_SOCKET) {
    int error = WSAGetLastError();
    WSACleanup();
    return -static_cast<jlong>(error);
  }
  auto fail = [&]() -> jlong {
    int error = WSAGetLastError();
    closesocket(s);
    WSACleanup();
    return -static_cast<jlong>(error ? error : ERROR_GEN_FAILURE);
  };
  auto setsockopt = ws.setsockopt;
  const int level = family == 4 ? IPPROTO_IP : IPPROTO_IPV6;
  BOOL yes = TRUE;
  DWORD one = 1, selected = static_cast<DWORD>(index), hops = 255;
  // An ephemeral port of this socket alone: no other socket can take its unicast.
  if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof(yes))) {
    return fail();
  }
  if (family == 6 &&
      setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one))) return fail();
  // IP_IFLIST and IPV6_IFLIST share their values; both take native DWORDs.
  if (setsockopt(s, level, IP_IFLIST, reinterpret_cast<const char*>(&one), sizeof(one)) ||
      setsockopt(s, level, IP_ADD_IFLIST, reinterpret_cast<const char*>(&selected), sizeof(selected))) {
    return fail();
  }
  sockaddr_storage local{};
  int local_size;
  if (family == 4) {
    reinterpret_cast<sockaddr_in*>(&local)->sin_family = AF_INET;
    local_size = sizeof(sockaddr_in);
  } else {
    reinterpret_cast<sockaddr_in6*>(&local)->sin6_family = AF_INET6;
    local_size = sizeof(sockaddr_in6);
  }
  if (ws.bind(s, reinterpret_cast<sockaddr*>(&local), local_size)) return fail();
  // An ICMP port-unreachable must not turn into a socket error on later receives.
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
  {
    BOOL report = FALSE;
    DWORD returned = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &returned, nullptr, nullptr);
  }
  if (family == 4) {
    DWORD out = network_order(selected);  // an index in 0.0.0.0/8 selects the interface
    if (setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&out), sizeof(out)) ||
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&hops), sizeof(hops)) ||
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&one), sizeof(one))) {
      return fail();
    }
  } else {
    if (setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_IF, reinterpret_cast<const char*>(&selected), sizeof(selected)) ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, reinterpret_cast<const char*>(&hops), sizeof(hops)) ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, reinterpret_cast<const char*>(&one), sizeof(one))) {
      return fail();
    }
  }
  std::lock_guard<std::mutex> guard(mdns_sockets().lock);
  uintptr_t id = mdns_sockets().next_id++;
  mdns_sockets().entries.emplace(id, MdnsSocket{s, family, selected});
  return static_cast<jlong>(id);
}

jint mdns_send(JNIEnv* env, jclass, jlong id, jbyteArray packet) {
  MdnsSocket entry;
  if (!packet || !lookup_socket(id, &entry)) return ERROR_INVALID_HANDLE;
  jsize length = env->GetArrayLength(packet);
  if (length <= 0 || length > 9000) return ERROR_INVALID_PARAMETER;
  std::vector<char> bytes(length);
  env->GetByteArrayRegion(packet, 0, length, reinterpret_cast<jbyte*>(bytes.data()));
  sockaddr_storage to{};
  int to_size;
  if (entry.family == 4) {
    auto* in = reinterpret_cast<sockaddr_in*>(&to);
    in->sin_family = AF_INET;
    in->sin_port = kMdnsPort;
    in->sin_addr.s_addr = kMdnsGroup4;
    to_size = sizeof(sockaddr_in);
  } else {
    auto* in6 = reinterpret_cast<sockaddr_in6*>(&to);
    in6->sin6_family = AF_INET6;
    in6->sin6_port = kMdnsPort;
    in6->sin6_scope_id = entry.index;
    memcpy(&in6->sin6_addr, kMdnsGroup6, sizeof(kMdnsGroup6));
    to_size = sizeof(sockaddr_in6);
  }
  WSABUF buffer{static_cast<ULONG>(length), bytes.data()};
  DWORD sent = 0;
  if (WSASendTo(entry.socket, &buffer, 1, &sent, 0, reinterpret_cast<sockaddr*>(&to), to_size, nullptr,
                nullptr) != 0) {
    return WSAGetLastError();
  }
  return sent == static_cast<DWORD>(length) ? 0 : ERROR_WRITE_FAULT;
}

jbyteArray mdns_receive(JNIEnv* env, jclass, jlong id, jint timeout) {
  MdnsSocket entry;
  if (!lookup_socket(id, &entry)) return nullptr;
  WSAPOLLFD poll{};
  poll.fd = entry.socket;
  poll.events = POLLRDNORM;
  if (WSAPoll(&poll, 1, timeout > 0 ? timeout : 0) <= 0 || !(poll.revents & POLLRDNORM)) return nullptr;
  std::vector<char> data(9000);
  sockaddr_storage from{};
  int from_size = sizeof(from);
  WSABUF buffer{static_cast<ULONG>(data.size()), data.data()};
  DWORD received = 0, flags = 0;
  if (WSARecvFrom(entry.socket, &buffer, 1, &received, &flags, reinterpret_cast<sockaddr*>(&from),
                  &from_size, nullptr, nullptr) != 0) {
    return nullptr;  // includes WSAEMSGSIZE: never parse a truncated message
  }
  if (received == 0) return nullptr;
  // RFC 6762 section 6: multicast responses are sent from port 5353.
  USHORT port = from.ss_family == AF_INET ? reinterpret_cast<sockaddr_in*>(&from)->sin_port
                                          : reinterpret_cast<sockaddr_in6*>(&from)->sin6_port;
  if (port != kMdnsPort) return nullptr;
  const char* bytes_in = data.data();
  jbyteArray out = env->NewByteArray(static_cast<jsize>(received));
  if (out) env->SetByteArrayRegion(out, 0, static_cast<jsize>(received), reinterpret_cast<const jbyte*>(bytes_in));
  return out;
}

void mdns_close(JNIEnv*, jclass, jlong id) {
  SOCKET s;
  {
    std::lock_guard<std::mutex> guard(mdns_sockets().lock);
    auto it = mdns_sockets().entries.find(static_cast<uintptr_t>(id));
    if (it == mdns_sockets().entries.end()) return;
    s = it->second.socket;
    mdns_sockets().entries.erase(it);
  }
  closesocket(s);
  WSACleanup();
}

// One wait over all of a worker's sockets: the index of a readable one, or -1.
jint mdns_poll(JNIEnv* env, jclass, jlongArray handles, jint timeout) {
  jsize count = handles ? env->GetArrayLength(handles) : 0;
  if (count <= 0 || count > 256) return -1;
  std::vector<jlong> ids(count);
  env->GetLongArrayRegion(handles, 0, count, ids.data());
  std::vector<WSAPOLLFD> polls;
  std::vector<jint> positions;
  for (jsize i = 0; i < count; ++i) {
    MdnsSocket entry;
    if (!lookup_socket(ids[i], &entry)) continue;
    WSAPOLLFD poll{};
    poll.fd = entry.socket;
    poll.events = POLLRDNORM;
    polls.push_back(poll);
    positions.push_back(i);
  }
  if (polls.empty()) {
    // No socket to wait on: wait out the timeout so the caller cannot spin.
    if (timeout > 0) Sleep(static_cast<DWORD>(timeout));
    return -1;
  }
  // Only a datagram counts. A pending socket error (POLLERR/POLLHUP) is consumed
  // here and the wait continues for the rest of the timeout, so an error can
  // never make the worker spin.
  const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout > 0 ? timeout : 0);
  for (;;) {
    const ULONGLONG now = GetTickCount64();
    const int remaining = now >= deadline ? 0 : static_cast<int>(deadline - now);
    for (auto& poll : polls) poll.revents = 0;
    if (WSAPoll(polls.data(), static_cast<ULONG>(polls.size()), remaining) <= 0) return -1;
    bool errors = false;
    for (size_t i = 0; i < polls.size(); ++i) {
      if (polls[i].revents & POLLRDNORM) return positions[i];
      if (polls[i].revents & POLLERR) {
        // Reading SO_ERROR clears the pending error without blocking.
        errors = true;
        int error = 0;
        int size = sizeof(error);
        const MdnsWinsock& ws = winsock();
        if (ws.getsockopt != nullptr) {
          ws.getsockopt(polls[i].fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size);
        }
      }
    }
    // A socket that is hung up or no longer valid will never be readable: stop
    // polling it instead of returning to the same report.
    for (size_t i = polls.size(); i-- > 0;) {
      if (polls[i].revents & (POLLHUP | POLLNVAL)) {
        errors = true;
        polls.erase(polls.begin() + static_cast<std::ptrdiff_t>(i));
        positions.erase(positions.begin() + static_cast<std::ptrdiff_t>(i));
      }
    }
    if (polls.empty()) {
      // Every socket was dropped: wait out the rest instead of returning at once.
      if (remaining > 0) Sleep(static_cast<DWORD>(remaining));
      return -1;
    }
    if (!errors || remaining == 0) return -1;
  }
}

// Increments whenever Windows reports an interface or unicast address change, so
// workers re-read the interfaces only when they changed.
std::atomic<int64_t>& address_generation() { static auto* value = new std::atomic<int64_t>(1); return *value; }
void NETIOAPI_API_ on_interface_change(PVOID, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) {
  ++address_generation();
}
void NETIOAPI_API_ on_address_change(PVOID, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE) {
  ++address_generation();
}
jlong mdns_generation(JNIEnv*, jclass) {
  // Process lifetime: registered once, never cancelled (no callback after unload).
  static const bool registered = [] {
    HANDLE interfaces = nullptr, addresses = nullptr;
    bool ok = NotifyIpInterfaceChange(AF_UNSPEC, on_interface_change, nullptr, FALSE, &interfaces) == NO_ERROR;
    ok &= NotifyUnicastIpAddressChange(AF_UNSPEC, on_address_change, nullptr, FALSE, &addresses) == NO_ERROR;
    return ok;
  }();
  // Without notifications, report a new generation each call (re-read every time).
  return registered ? address_generation().load() : ++address_generation();
}

jint mdns_count(JNIEnv*, jclass) {
  std::lock_guard<std::mutex> guard(mdns_sockets().lock);
  return static_cast<jint>(mdns_sockets().entries.size());
}

// --- Registration through Windows' DNS-SD responder -------------------------------
using RegisterFn = DWORD(WINAPI*)(PDNS_SERVICE_REGISTER_REQUEST, PDNS_SERVICE_CANCEL);
using RegisterCancelFn = DWORD(WINAPI*)(PDNS_SERVICE_CANCEL);
using FreeInstanceFn = VOID(WINAPI*)(PDNS_SERVICE_INSTANCE);
struct RegisterApi {
  HMODULE dll = LoadLibraryExW(L"dnsapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  RegisterFn reg = dll ? reinterpret_cast<RegisterFn>(GetProcAddress(dll, "DnsServiceRegister")) : nullptr;
  RegisterFn dereg = dll ? reinterpret_cast<RegisterFn>(GetProcAddress(dll, "DnsServiceDeRegister")) : nullptr;
  RegisterCancelFn cancel =
      dll ? reinterpret_cast<RegisterCancelFn>(GetProcAddress(dll, "DnsServiceRegisterCancel")) : nullptr;
  FreeInstanceFn free_instance =
      dll ? reinterpret_cast<FreeInstanceFn>(GetProcAddress(dll, "DnsServiceFreeInstance")) : nullptr;
  bool supported() const { return reg && dereg && cancel && free_instance; }
};
RegisterApi& register_api() { static auto* value = new RegisterApi; return *value; }

struct RegistrationEvent {
  char kind;  // 'r' registration completion, 'd' deregistration completion
  DWORD status;
  std::wstring name;
};
// Owns every string and array the request points to. Windows may refer to them
// until the completion callback, so an entry is freed only after Java has seen a
// completion and released it; a request Windows never completed stays allocated.
struct Registration {
  std::mutex lock;
  std::condition_variable changed;
  std::deque<RegistrationEvent> events;
  std::wstring instance, host, selected;
  std::vector<std::wstring> keys, values;
  std::vector<PWSTR> key_ptrs, value_ptrs;
  DNS_SERVICE_INSTANCE service{};
  DNS_SERVICE_INSTANCE deregister_service{};
  DNS_SERVICE_REGISTER_REQUEST request{};
  DNS_SERVICE_REGISTER_REQUEST deregister_request{};
  DNS_SERVICE_CANCEL cancel{};
  bool register_done = false;
  bool registered = false;
  bool deregister_started = false;
  bool deregister_done = false;
};
struct Registrations {
  std::mutex lock;
  std::map<uintptr_t, std::shared_ptr<Registration>> entries;
  uintptr_t next_id = 1;
};
Registrations& registrations() { static auto* value = new Registrations; return *value; }
constexpr size_t kMaxRegistrations = 512;

std::shared_ptr<Registration> find_registration(uintptr_t id) {
  std::lock_guard<std::mutex> guard(registrations().lock);
  auto it = registrations().entries.find(id);
  return it == registrations().entries.end() ? nullptr : it->second;
}

void complete_registration(PVOID context, DWORD status, PDNS_SERVICE_INSTANCE instance, char kind) {
  auto op = find_registration(reinterpret_cast<uintptr_t>(context));
  if (op) {
    std::lock_guard<std::mutex> guard(op->lock);
    RegistrationEvent event{kind, status, {}};
    if (kind == 'r') {
      op->register_done = true;
      if (status == ERROR_SUCCESS && instance && instance->pszInstanceName) {
        op->selected = instance->pszInstanceName;
        op->registered = true;
      }
      event.name = op->selected;
    } else {
      op->deregister_done = true;
    }
    op->events.push_back(std::move(event));
    op->changed.notify_all();
  }
  if (instance) register_api().free_instance(instance);
}
void WINAPI on_registered(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance) {
  complete_registration(context, status, instance, 'r');
}
void WINAPI on_deregistered(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance) {
  complete_registration(context, status, instance, 'd');
}

std::wstring java_wstring(JNIEnv* env, jstring value) {
  if (!value) return {};
  const jchar* chars = env->GetStringChars(value, nullptr);
  if (!chars) return {};
  std::wstring out(reinterpret_cast<const wchar_t*>(chars), env->GetStringLength(value));
  env->ReleaseStringChars(value, chars);
  return out;
}

jlong service_register(JNIEnv* env, jclass, jstring instance, jstring host, jint port, jobjectArray keys,
                       jobjectArray values, jint index) {
  if (!internet(env)) return -ERROR_ACCESS_DENIED;
  if (!register_api().supported()) return -ERROR_NOT_SUPPORTED;
  if (!instance || !host || port <= 0 || port > 65535 || index < 0) return -ERROR_INVALID_PARAMETER;
  jsize count = keys ? env->GetArrayLength(keys) : 0;
  if ((values ? env->GetArrayLength(values) : 0) != count) return -ERROR_INVALID_PARAMETER;
  auto op = std::make_shared<Registration>();
  op->instance = java_wstring(env, instance);
  op->host = java_wstring(env, host);
  if (op->instance.empty() || op->host.empty() || op->instance.find(L'\0') != std::wstring::npos) {
    return -ERROR_INVALID_PARAMETER;
  }
  op->keys.reserve(count);
  op->values.reserve(count);
  std::vector<bool> has_value(count);
  for (jsize i = 0; i < count; i++) {
    auto key = static_cast<jstring>(env->GetObjectArrayElement(keys, i));
    auto value = static_cast<jstring>(env->GetObjectArrayElement(values, i));
    op->keys.push_back(java_wstring(env, key));
    has_value[i] = value != nullptr;
    op->values.push_back(java_wstring(env, value));
    if (key) env->DeleteLocalRef(key);
    if (value) env->DeleteLocalRef(value);
    if (op->keys.back().empty()) return -ERROR_INVALID_PARAMETER;
  }
  for (jsize i = 0; i < count; i++) {
    op->key_ptrs.push_back(op->keys[i].data());
    op->value_ptrs.push_back(has_value[i] ? op->values[i].data() : nullptr);
  }
  op->service.pszInstanceName = op->instance.data();
  op->service.pszHostName = op->host.data();
  op->service.wPort = static_cast<WORD>(port);
  op->service.dwPropertyCount = static_cast<DWORD>(count);
  op->service.keys = count ? op->key_ptrs.data() : nullptr;
  op->service.values = count ? op->value_ptrs.data() : nullptr;
  op->service.dwInterfaceIndex = static_cast<DWORD>(index);
  uintptr_t id;
  {
    std::lock_guard<std::mutex> guard(registrations().lock);
    if (registrations().entries.size() >= kMaxRegistrations) return -ERROR_TOO_MANY_CMDS;
    id = registrations().next_id++;
    registrations().entries.emplace(id, op);
  }
  op->request.Version = DNS_QUERY_REQUEST_VERSION1;
  op->request.InterfaceIndex = static_cast<ULONG>(index);
  op->request.pServiceInstance = &op->service;
  op->request.pRegisterCompletionCallback = on_registered;
  op->request.pQueryContext = reinterpret_cast<void*>(id);
  DWORD status = register_api().reg(&op->request, &op->cancel);
  if (status != DNS_REQUEST_PENDING) {
    std::lock_guard<std::mutex> guard(registrations().lock);
    registrations().entries.erase(id);
    return -static_cast<jlong>(status ? status : ERROR_GEN_FAILURE);
  }
  return static_cast<jlong>(id);
}

jobjectArray register_poll(JNIEnv* env, jclass, jlong id, jint timeout) {
  auto op = find_registration(static_cast<uintptr_t>(id));
  if (!op) return nullptr;
  RegistrationEvent event;
  {
    std::unique_lock<std::mutex> guard(op->lock);
    if (op->events.empty()) {
      op->changed.wait_for(guard, std::chrono::milliseconds(timeout < 0 ? 0 : timeout),
                          [&] { return !op->events.empty(); });
    }
    if (op->events.empty()) return nullptr;
    event = std::move(op->events.front());
    op->events.pop_front();
  }
  jclass strings = env->FindClass("java/lang/String");
  if (!strings) return nullptr;
  jobjectArray out = env->NewObjectArray(3, strings, nullptr);
  env->DeleteLocalRef(strings);
  if (!out) return nullptr;
  const std::wstring fields[] = {std::wstring(1, static_cast<wchar_t>(event.kind)),
                                 std::to_wstring(event.status), event.name};
  for (jsize i = 0; i < 3; i++) {
    jstring value = env->NewString(reinterpret_cast<const jchar*>(fields[i].data()), fields[i].size());
    if (!value) return nullptr;
    env->SetObjectArrayElement(out, i, value);
    env->DeleteLocalRef(value);
  }
  return out;
}

jint register_cancel(JNIEnv*, jclass, jlong id) {
  auto op = find_registration(static_cast<uintptr_t>(id));
  if (!op) return ERROR_INVALID_HANDLE;
  {
    std::lock_guard<std::mutex> guard(op->lock);
    if (op->register_done) return ERROR_SUCCESS;
  }
  // The completion callback may run synchronously; never hold op->lock here.
  return static_cast<jint>(register_api().cancel(&op->cancel));
}

jint service_deregister(JNIEnv*, jclass, jlong id) {
  auto op = find_registration(static_cast<uintptr_t>(id));
  if (!op) return ERROR_INVALID_HANDLE;
  {
    std::lock_guard<std::mutex> guard(op->lock);
    if (!op->registered || op->deregister_started) return ERROR_INVALID_STATE;
    op->deregister_started = true;
    // Deregister the name Windows actually selected (it may have been renamed).
    op->deregister_service = op->service;
    op->deregister_service.pszInstanceName = op->selected.data();
    op->deregister_request = op->request;
    op->deregister_request.pServiceInstance = &op->deregister_service;
    op->deregister_request.pRegisterCompletionCallback = on_deregistered;
  }
  DWORD status = register_api().dereg(&op->deregister_request, nullptr);
  {
    std::lock_guard<std::mutex> guard(op->lock);
    if (status == ERROR_SUCCESS) op->deregister_done = true;  // completed synchronously
    else if (status != DNS_REQUEST_PENDING) op->deregister_started = false;
  }
  // DNS_REQUEST_PENDING: a 'd' completion follows; ERROR_SUCCESS: already done.
  return static_cast<jint>(status);
}

jboolean register_release(JNIEnv*, jclass, jlong id) {
  std::lock_guard<std::mutex> registry_guard(registrations().lock);
  auto it = registrations().entries.find(static_cast<uintptr_t>(id));
  if (it == registrations().entries.end()) return true;
  auto keep = it->second;
  std::lock_guard<std::mutex> guard(keep->lock);
  // Free only after Windows completed every request that refers to this storage.
  bool idle = keep->register_done && (!keep->deregister_started || keep->deregister_done);
  if (!idle) return false;
  registrations().entries.erase(it);
  return true;
}

jint registration_count(JNIEnv*, jclass) {
  std::lock_guard<std::mutex> guard(registrations().lock);
  return static_cast<jint>(registrations().entries.size());
}

jstring host_name(JNIEnv* env, jclass) {
  if (!internet(env)) return nullptr;
  wchar_t name[256];
  DWORD size = 256;
  if (!GetComputerNameExW(ComputerNameDnsHostname, name, &size) || size == 0) return nullptr;
  return env->NewString(reinterpret_cast<const jchar*>(name), size);
}

const JNINativeMethod kMethods[] = {
  {"nativeMdnsOpen", "(II)J", NATIVEHELPER_SYSV_JNI_ENTRY(mdns_open)},
  {"nativeMdnsSend", "(J[B)I", NATIVEHELPER_SYSV_JNI_ENTRY(mdns_send)},
  {"nativeMdnsReceive", "(JI)[B", NATIVEHELPER_SYSV_JNI_ENTRY(mdns_receive)},
  {"nativeMdnsClose", "(J)V", NATIVEHELPER_SYSV_JNI_ENTRY(mdns_close)},
  {"nativeMdnsSockets", "()I", NATIVEHELPER_SYSV_JNI_ENTRY(mdns_count)},
  {"nativeMdnsPoll", "([JI)I", NATIVEHELPER_SYSV_JNI_ENTRY(mdns_poll)},
  {"nativeAddressGeneration", "()J", NATIVEHELPER_SYSV_JNI_ENTRY(mdns_generation)},
  {"nativeRegister", "(Ljava/lang/String;Ljava/lang/String;I[Ljava/lang/String;[Ljava/lang/String;I)J",
   NATIVEHELPER_SYSV_JNI_ENTRY(service_register)},
  {"nativeRegisterPoll", "(JI)[Ljava/lang/String;", NATIVEHELPER_SYSV_JNI_ENTRY(register_poll)},
  {"nativeRegisterCancel", "(J)I", NATIVEHELPER_SYSV_JNI_ENTRY(register_cancel)},
  {"nativeDeregister", "(J)I", NATIVEHELPER_SYSV_JNI_ENTRY(service_deregister)},
  {"nativeRegisterRelease", "(J)Z", NATIVEHELPER_SYSV_JNI_ENTRY(register_release)},
  {"nativeRegistrations", "()I", NATIVEHELPER_SYSV_JNI_ENTRY(registration_count)},
  {"nativeHostName", "()Ljava/lang/String;", NATIVEHELPER_SYSV_JNI_ENTRY(host_name)},
  {"nativeSupported", "()Z", NATIVEHELPER_SYSV_JNI_ENTRY(supported)},
  {"nativeInterfaces", "()[I", NATIVEHELPER_SYSV_JNI_ENTRY(interfaces)},
  {"nativeStart", "(Ljava/lang/String;I)J", NATIVEHELPER_SYSV_JNI_ENTRY(start)},
  {"nativeAttachBaseLoss", "(J)I", NATIVEHELPER_SYSV_JNI_ENTRY(attach_base_loss)},
  {"nativePoll", "(JI)[Ljava/lang/String;", NATIVEHELPER_SYSV_JNI_ENTRY(poll)},
  {"nativeCancel", "(J)I", NATIVEHELPER_SYSV_JNI_ENTRY(cancel)},
  {"nativeRelease", "(J)Z", NATIVEHELPER_SYSV_JNI_ENTRY(release)},
  {"nativeActive", "()I", NATIVEHELPER_SYSV_JNI_ENTRY(active)},
  {"nativeBaseGoodbyes", "()J", NATIVEHELPER_SYSV_JNI_ENTRY(goodbyes)},
  {"nativeLastPtrTtl", "()J", NATIVEHELPER_SYSV_JNI_ENTRY(ptr_ttl)},
  {"nativeDiagnostics", "()[J", NATIVEHELPER_SYSV_JNI_ENTRY(diagnostic_snapshot)},
};
jint on_load(JavaVM* vm, void*) {
  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
  jclass c = env->FindClass("com/gesher/net/WindowsNsd");
  if (!c) return JNI_ERR;
  int result = env->RegisterNatives(c, kMethods, sizeof(kMethods) / sizeof(kMethods[0]));
  env->DeleteLocalRef(c);
  return result == JNI_OK ? JNI_VERSION_1_6 : JNI_ERR;
}
const gesher_builtin_symbol kSymbols[] = {{"JNI_OnLoad", reinterpret_cast<void*>(&on_load)}};
const bool registered = [] {
  gesher_register_builtin_library("libgesher_nsd.so", kSymbols, 1);
  return true;
}();
}  // namespace
