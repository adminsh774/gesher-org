// gesher-base: name resolution on Darwin over the host resolver, with
// addrinfo/sockaddr/flag/error translation at the boundary.
#include <errno.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdlib.h>
#include <unistd.h>

#include <gesher/inet.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

// Darwin ai_flags / NI flags / EAI values.
constexpr int kHostAiPassive = 0x0001;
constexpr int kHostAiCanonname = 0x0002;
constexpr int kHostAiNumericHost = 0x0004;
constexpr int kHostAiNumericServ = 0x0008;
constexpr int kHostAiV4Mapped = 0x0800;
constexpr int kHostAiAll = 0x0100;
constexpr int kHostAiAddrConfig = 0x0400;
constexpr int kHostNiNumericHost = 0x02;
constexpr int kHostNiNumericServ = 0x08;
constexpr int kHostNiNoFqdn = 0x04;
constexpr int kHostNiNameReqd = 0x10;
constexpr int kHostNiDgram = 0x20;
[[maybe_unused]] constexpr int kHostNiMaxHost = 1025;  // host buffer size; guest buffers use guest NI_MAXHOST
[[maybe_unused]] constexpr int kHostNiMaxServ = 32;    // host buffer size; guest buffers use guest NI_MAXSERV

struct HostAddrinfo {
  int ai_flags;
  int ai_family;
  int ai_socktype;
  int ai_protocol;
  socklen_t ai_addrlen;
  char* ai_canonname;
  struct sockaddr* ai_addr;
  HostAddrinfo* ai_next;
};

int HostAiFlags(int guest_flags) {
  int host = 0;
  if (guest_flags & AI_PASSIVE) host |= kHostAiPassive;
  if (guest_flags & AI_CANONNAME) host |= kHostAiCanonname;
  if (guest_flags & AI_NUMERICHOST) host |= kHostAiNumericHost;
  if (guest_flags & AI_NUMERICSERV) host |= kHostAiNumericServ;
  if (guest_flags & AI_V4MAPPED) host |= kHostAiV4Mapped;
  if (guest_flags & AI_ALL) host |= kHostAiAll;
  if (guest_flags & AI_ADDRCONFIG) host |= kHostAiAddrConfig;
  return host;
}

int GuestAiFlags(int host_flags) {
  int guest = 0;
  if (host_flags & kHostAiPassive) guest |= AI_PASSIVE;
  if (host_flags & kHostAiCanonname) guest |= AI_CANONNAME;
  if (host_flags & kHostAiNumericHost) guest |= AI_NUMERICHOST;
  if (host_flags & kHostAiNumericServ) guest |= AI_NUMERICSERV;
  if (host_flags & kHostAiV4Mapped) guest |= AI_V4MAPPED;
  if (host_flags & kHostAiAll) guest |= AI_ALL;
  if (host_flags & kHostAiAddrConfig) guest |= AI_ADDRCONFIG;
  return guest;
}

int HostFamily(int guest_family) {
  switch (guest_family) {
    case AF_UNSPEC:
      return 0;
    case AF_INET:
      return 2;
    case AF_INET6:
      return 30;
    default:
      return -1;
  }
}

int GuestFamily(int host_family) {
  switch (host_family) {
    case 0:
      return AF_UNSPEC;
    case 2:
      return AF_INET;
    case 30:
      return AF_INET6;
    default:
      return host_family;
  }
}

int ToGuestEai(int host_error) {
  // Darwin EAI values: BADFLAGS 3, NONAME 8, AGAIN 2, FAIL 4, NODATA 7,
  // FAMILY 5, SOCKTYPE 10, SERVICE 9, MEMORY 6, SYSTEM 11, OVERFLOW 14.
  switch (host_error) {
    case 0:
      return 0;
    case 3:
      return EAI_BADFLAGS;
    case 8:
      return EAI_NONAME;
    case 2:
      return EAI_AGAIN;
    case 4:
      return EAI_FAIL;
    case 7:
      return EAI_NODATA;
    case 5:
      return EAI_FAMILY;
    case 10:
      return EAI_SOCKTYPE;
    case 9:
      return EAI_SERVICE;
    case 6:
      return EAI_MEMORY;
    case 11:
      return EAI_SYSTEM;
    case 14:
      return EAI_OVERFLOW;
    default:
      return EAI_FAIL;
  }
}

thread_local int g_h_errno = 0;

struct HostentStorage {
  struct hostent entry{};
  std::string name;
  std::vector<char*> aliases;
  std::vector<char*> addresses;
  std::vector<std::string> address_bytes;
  std::vector<std::string> alias_strings;
};
thread_local HostentStorage g_hostent;

struct ServentStorage {
  struct servent entry{};
  std::string name;
  std::string proto;
  std::vector<char*> aliases;
  std::vector<std::string> alias_strings;
};
thread_local ServentStorage g_servent;

struct ProtoentStorage {
  struct protoent entry{};
  std::string name;
  std::vector<char*> aliases;
  std::vector<std::string> alias_strings;
};
thread_local ProtoentStorage g_protoent;

struct HostHostent {
  char* h_name;
  char** h_aliases;
  int h_addrtype;
  int h_length;
  char** h_addr_list;
};

struct HostServent {
  char* s_name;
  char** s_aliases;
  int s_port;
  char* s_proto;
};

struct HostProtoent {
  char* p_name;
  char** p_aliases;
  int p_proto;
};

void CopyHostent(const HostHostent* host) {
  g_hostent = HostentStorage{};
  g_hostent.name = host->h_name != nullptr ? host->h_name : "";
  for (char** alias = host->h_aliases; alias != nullptr && *alias != nullptr; ++alias) {
    g_hostent.alias_strings.push_back(*alias);
  }
  for (std::string& alias : g_hostent.alias_strings) g_hostent.aliases.push_back(alias.data());
  g_hostent.aliases.push_back(nullptr);
  int length = host->h_length;
  for (char** addr = host->h_addr_list; addr != nullptr && *addr != nullptr; ++addr) {
    g_hostent.address_bytes.push_back(std::string(*addr, static_cast<size_t>(length)));
  }
  for (std::string& bytes : g_hostent.address_bytes) g_hostent.addresses.push_back(bytes.data());
  g_hostent.addresses.push_back(nullptr);
  g_hostent.entry.h_name = g_hostent.name.data();
  g_hostent.entry.h_aliases = g_hostent.aliases.data();
  g_hostent.entry.h_addrtype = GuestFamily(host->h_addrtype);
  g_hostent.entry.h_length = length;
  g_hostent.entry.h_addr_list = g_hostent.addresses.data();
}

}  // namespace
}  // namespace gesher

extern "C" {

int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                struct addrinfo** res) {
  if (!gesher_inet_allowed()) {
    errno = EACCES;
    return EAI_SYSTEM;
  }
  gesher::HostAddrinfo host_hints{};
  const gesher::HostAddrinfo* hints_ptr = nullptr;
  if (hints != nullptr) {
    host_hints.ai_flags = gesher::HostAiFlags(hints->ai_flags);
    int family = gesher::HostFamily(hints->ai_family);
    if (family < 0) return EAI_FAMILY;
    host_hints.ai_family = family;
    host_hints.ai_socktype = hints->ai_socktype;
    host_hints.ai_protocol = hints->ai_protocol;
    hints_ptr = &host_hints;
  }
  using Fn = int (*)(const char*, const char*, const gesher::HostAddrinfo*, gesher::HostAddrinfo**);
  static Fn fn = gesher::host::Resolve<Fn>("getaddrinfo");
  gesher::HostAddrinfo* host_result = nullptr;
  int result = fn(node, service, hints_ptr, &host_result);
  if (result != 0) return gesher::ToGuestEai(result);

  struct addrinfo* head = nullptr;
  struct addrinfo** tail = &head;
  for (gesher::HostAddrinfo* entry = host_result; entry != nullptr; entry = entry->ai_next) {
    auto* guest = static_cast<struct addrinfo*>(calloc(1, sizeof(struct addrinfo)));
    if (guest == nullptr) {
      freeaddrinfo(head);
      using FreeFn = void (*)(gesher::HostAddrinfo*);
      static FreeFn free_fn = gesher::host::Resolve<FreeFn>("freeaddrinfo");
      free_fn(host_result);
      return EAI_MEMORY;
    }
    guest->ai_flags = gesher::GuestAiFlags(entry->ai_flags);
    guest->ai_family = gesher::GuestFamily(entry->ai_family);
    guest->ai_socktype = entry->ai_socktype;
    guest->ai_protocol = entry->ai_protocol;
    if (entry->ai_addr != nullptr && entry->ai_addrlen > 0) {
      guest->ai_addr = static_cast<struct sockaddr*>(malloc(entry->ai_addrlen));
      guest->ai_addrlen = gesher::ConvertHostSockaddr(entry->ai_addr, entry->ai_addrlen,
                                                      guest->ai_addr, entry->ai_addrlen);
    }
    if (entry->ai_canonname != nullptr) guest->ai_canonname = strdup(entry->ai_canonname);
    *tail = guest;
    tail = &guest->ai_next;
  }
  using FreeFn = void (*)(gesher::HostAddrinfo*);
  static FreeFn free_fn = gesher::host::Resolve<FreeFn>("freeaddrinfo");
  free_fn(host_result);
  *res = head;
  return 0;
}

void freeaddrinfo(struct addrinfo* res) {
  while (res != nullptr) {
    struct addrinfo* next = res->ai_next;
    free(res->ai_addr);
    free(res->ai_canonname);
    free(res);
    res = next;
  }
}

const char* gai_strerror(int errcode) {
  switch (errcode) {
    case 0:
      return "Success";
    case EAI_BADFLAGS:
      return "Bad value for ai_flags";
    case EAI_NONAME:
      return "Name or service not known";
    case EAI_AGAIN:
      return "Temporary failure in name resolution";
    case EAI_FAIL:
      return "Non-recoverable failure in name resolution";
    case EAI_NODATA:
      return "No address associated with hostname";
    case EAI_FAMILY:
      return "ai_family not supported";
    case EAI_SOCKTYPE:
      return "ai_socktype not supported";
    case EAI_SERVICE:
      return "Servname not supported for ai_socktype";
    case EAI_ADDRFAMILY:
      return "Address family for hostname not supported";
    case EAI_MEMORY:
      return "Memory allocation failure";
    case EAI_SYSTEM:
      return "System error";
    case EAI_OVERFLOW:
      return "Argument buffer overflow";
    default:
      return "Unknown error";
  }
}

int getnameinfo(const struct sockaddr* addr, socklen_t addrlen, char* host, socklen_t hostlen,
                char* serv, socklen_t servlen, int flags) {
  unsigned char host_addr[128];
  socklen_t host_len = sizeof(host_addr);
  if (!gesher::ConvertGuestSockaddr(addr, addrlen, host_addr, &host_len)) return EAI_FAMILY;
  int host_flags = 0;
  if (flags & NI_NUMERICHOST) host_flags |= gesher::kHostNiNumericHost;
  if (flags & NI_NUMERICSERV) host_flags |= gesher::kHostNiNumericServ;
  if (flags & NI_NOFQDN) host_flags |= gesher::kHostNiNoFqdn;
  if (flags & NI_NAMEREQD) host_flags |= gesher::kHostNiNameReqd;
  if (flags & NI_DGRAM) host_flags |= gesher::kHostNiDgram;
  using Fn = int (*)(const struct sockaddr*, socklen_t, char*, socklen_t, char*, socklen_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("getnameinfo");
  int result = fn(reinterpret_cast<const struct sockaddr*>(host_addr), host_len, host, hostlen,
                  serv, servlen, host_flags);
  if (result != 0) return gesher::ToGuestEai(result);
  return 0;
}

int* __get_h_errno(void) { return &gesher::g_h_errno; }

struct hostent* gethostbyname(const char* name) {
  using Fn = gesher::HostHostent* (*)(const char*);
  static Fn fn = gesher::host::Resolve<Fn>("gethostbyname");
  gesher::HostHostent* host = fn(name);
  if (host == nullptr) {
    gesher::g_h_errno = HOST_NOT_FOUND;
    return nullptr;
  }
  gesher::CopyHostent(host);
  return &gesher::g_hostent.entry;
}

struct hostent* gethostbyname2(const char* name, int family) {
  int host_family = gesher::HostFamily(family);
  if (host_family < 0) {
    gesher::g_h_errno = NO_RECOVERY;
    return nullptr;
  }
  using Fn = gesher::HostHostent* (*)(const char*, int);
  static Fn fn = gesher::host::Resolve<Fn>("gethostbyname2");
  gesher::HostHostent* host = fn(name, host_family);
  if (host == nullptr) {
    gesher::g_h_errno = HOST_NOT_FOUND;
    return nullptr;
  }
  gesher::CopyHostent(host);
  return &gesher::g_hostent.entry;
}

struct hostent* gethostbyaddr(const void* addr, socklen_t len, int type) {
  int host_family = gesher::HostFamily(type);
  if (host_family < 0) {
    gesher::g_h_errno = NO_RECOVERY;
    return nullptr;
  }
  using Fn = gesher::HostHostent* (*)(const void*, socklen_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("gethostbyaddr");
  gesher::HostHostent* host = fn(addr, len, host_family);
  if (host == nullptr) {
    gesher::g_h_errno = HOST_NOT_FOUND;
    return nullptr;
  }
  gesher::CopyHostent(host);
  return &gesher::g_hostent.entry;
}

struct servent* getservbyname(const char* name, const char* proto) {
  using Fn = gesher::HostServent* (*)(const char*, const char*);
  static Fn fn = gesher::host::Resolve<Fn>("getservbyname");
  gesher::HostServent* host = fn(name, proto);
  if (host == nullptr) return nullptr;
  gesher::g_servent = gesher::ServentStorage{};
  gesher::g_servent.name = host->s_name != nullptr ? host->s_name : "";
  gesher::g_servent.proto = host->s_proto != nullptr ? host->s_proto : "";
  for (char** alias = host->s_aliases; alias != nullptr && *alias != nullptr; ++alias) {
    gesher::g_servent.alias_strings.push_back(*alias);
  }
  for (std::string& alias : gesher::g_servent.alias_strings) {
    gesher::g_servent.aliases.push_back(alias.data());
  }
  gesher::g_servent.aliases.push_back(nullptr);
  gesher::g_servent.entry.s_name = gesher::g_servent.name.data();
  gesher::g_servent.entry.s_aliases = gesher::g_servent.aliases.data();
  gesher::g_servent.entry.s_port = host->s_port;
  gesher::g_servent.entry.s_proto = gesher::g_servent.proto.data();
  return &gesher::g_servent.entry;
}

struct servent* getservbyport(int port, const char* proto) {
  using Fn = gesher::HostServent* (*)(int, const char*);
  static Fn fn = gesher::host::Resolve<Fn>("getservbyport");
  gesher::HostServent* host = fn(port, proto);
  if (host == nullptr) return nullptr;
  gesher::g_servent = gesher::ServentStorage{};
  gesher::g_servent.name = host->s_name != nullptr ? host->s_name : "";
  gesher::g_servent.proto = host->s_proto != nullptr ? host->s_proto : "";
  for (char** alias = host->s_aliases; alias != nullptr && *alias != nullptr; ++alias) {
    gesher::g_servent.alias_strings.push_back(*alias);
  }
  for (std::string& alias : gesher::g_servent.alias_strings) {
    gesher::g_servent.aliases.push_back(alias.data());
  }
  gesher::g_servent.aliases.push_back(nullptr);
  gesher::g_servent.entry.s_name = gesher::g_servent.name.data();
  gesher::g_servent.entry.s_aliases = gesher::g_servent.aliases.data();
  gesher::g_servent.entry.s_port = host->s_port;
  gesher::g_servent.entry.s_proto = gesher::g_servent.proto.data();
  return &gesher::g_servent.entry;
}

struct protoent* getprotobyname(const char* name) {
  using Fn = gesher::HostProtoent* (*)(const char*);
  static Fn fn = gesher::host::Resolve<Fn>("getprotobyname");
  gesher::HostProtoent* host = fn(name);
  if (host == nullptr) return nullptr;
  gesher::g_protoent = gesher::ProtoentStorage{};
  gesher::g_protoent.name = host->p_name != nullptr ? host->p_name : "";
  for (char** alias = host->p_aliases; alias != nullptr && *alias != nullptr; ++alias) {
    gesher::g_protoent.alias_strings.push_back(*alias);
  }
  for (std::string& alias : gesher::g_protoent.alias_strings) {
    gesher::g_protoent.aliases.push_back(alias.data());
  }
  gesher::g_protoent.aliases.push_back(nullptr);
  gesher::g_protoent.entry.p_name = gesher::g_protoent.name.data();
  gesher::g_protoent.entry.p_aliases = gesher::g_protoent.aliases.data();
  gesher::g_protoent.entry.p_proto = host->p_proto;
  return &gesher::g_protoent.entry;
}

struct protoent* getprotobynumber(int proto) {
  using Fn = gesher::HostProtoent* (*)(int);
  static Fn fn = gesher::host::Resolve<Fn>("getprotobynumber");
  gesher::HostProtoent* host = fn(proto);
  if (host == nullptr) return nullptr;
  gesher::g_protoent = gesher::ProtoentStorage{};
  gesher::g_protoent.name = host->p_name != nullptr ? host->p_name : "";
  for (char** alias = host->p_aliases; alias != nullptr && *alias != nullptr; ++alias) {
    gesher::g_protoent.alias_strings.push_back(*alias);
  }
  for (std::string& alias : gesher::g_protoent.alias_strings) {
    gesher::g_protoent.aliases.push_back(alias.data());
  }
  gesher::g_protoent.aliases.push_back(nullptr);
  gesher::g_protoent.entry.p_name = gesher::g_protoent.name.data();
  gesher::g_protoent.entry.p_aliases = gesher::g_protoent.aliases.data();
  gesher::g_protoent.entry.p_proto = host->p_proto;
  return &gesher::g_protoent.entry;
}

// Interface-scoped resolution: resolve normally; interface binding is
// applied at connect time (gesher_bind_socket_interface). An explicit
// interface still resolves through the system resolver (Darwin scopes
// DNS per interface internally), and the returned addresses are the
// ones that interface's network would use.
int gesher_getaddrinfo_interface(const char* host, const char* service,
                                 const struct addrinfo* hints, uint32_t if_index,
                                 struct addrinfo** addresses) {
  (void)if_index;
  return getaddrinfo(host, service, hints, addresses);
}

int gesher_resolve_interface(const char* host, uint32_t if_index, char** addresses) {
  if (addresses == nullptr || host == nullptr) return EINVAL;
  *addresses = nullptr;
  struct addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* list = nullptr;
  int error = gesher_getaddrinfo_interface(host, nullptr, &hints, if_index, &list);
  if (error != 0) return error == EAI_SYSTEM ? errno : EHOSTUNREACH;
  std::string text;
  for (struct addrinfo* entry = list; entry != nullptr; entry = entry->ai_next) {
    char address[NI_MAXHOST];
    if (getnameinfo(entry->ai_addr, entry->ai_addrlen, address, sizeof(address), nullptr, 0,
                    NI_NUMERICHOST) == 0) {
      text += address;
      text += '\n';
    }
  }
  freeaddrinfo(list);
  if (text.empty()) return EHOSTUNREACH;
  *addresses = static_cast<char*>(malloc(text.size() + 1));
  if (*addresses == nullptr) return ENOMEM;
  memcpy(*addresses, text.c_str(), text.size() + 1);
  return 0;
}

}  // extern "C"

namespace gesher {
namespace {

// ------------------------------------------------------------ async DNS
// Android's raw asynchronous resolver over UDP/TCP DNS exchanges with
// the system nameservers (host /etc/resolv.conf).

struct DnsQuery {
  std::mutex mutex;
  std::vector<uint8_t> answer;
  int error = -EIO;
  int writer = -1;
  int active = -1;
  std::atomic<bool> cancelled{false};
};

std::mutex g_queries_mutex;
std::map<int, std::shared_ptr<DnsQuery>> g_queries;

std::vector<std::string> Nameservers() {
  std::vector<std::string> servers;
  int fd = host::open()("/etc/resolv.conf", O_RDONLY);
  if (fd < 0) return servers;
  std::string text;
  char buffer[4096];
  ssize_t n;
  while ((n = host::read()(fd, buffer, sizeof(buffer))) > 0) {
    text.append(buffer, static_cast<size_t>(n));
  }
  host::close()(fd);
  size_t at = 0;
  while (at < text.size()) {
    size_t end = text.find('\n', at);
    std::string line = text.substr(at, end == std::string::npos ? end : end - at);
    at = end == std::string::npos ? text.size() : end + 1;
    size_t hash = line.find('#');
    if (hash != std::string::npos) line.erase(hash);
    size_t semi = line.find(';');
    if (semi != std::string::npos) line.erase(semi);
    const char* keyword = "nameserver";
    size_t pos = line.find(keyword);
    if (pos == std::string::npos) continue;
    pos += strlen(keyword);
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
    size_t stop = pos;
    while (stop < line.size() && line[stop] != ' ' && line[stop] != '\t') ++stop;
    if (stop > pos) servers.push_back(line.substr(pos, stop - pos));
  }
  return servers;
}

bool DnsExchange(const std::shared_ptr<DnsQuery>& query, const std::string& server,
                 uint32_t if_index, const std::vector<uint8_t>& packet, bool tcp,
                 std::vector<uint8_t>* answer) {
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = tcp ? SOCK_STREAM : SOCK_DGRAM;
  hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
  struct addrinfo* list = nullptr;
  if (getaddrinfo(server.c_str(), "53", &hints, &list) != 0) return false;
  bool ok = false;
  for (struct addrinfo* entry = list; entry != nullptr && !ok; entry = entry->ai_next) {
    int fd = socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (fd < 0) continue;
    {
      std::lock_guard<std::mutex> lock(query->mutex);
      query->active = fd;
    }
    if (if_index != 0) gesher_bind_socket_interface(fd, if_index);
    struct timeval timeout{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if (connect(fd, entry->ai_addr, entry->ai_addrlen) == 0 && !query->cancelled.load()) {
      if (tcp) {
        uint16_t length = htons(static_cast<uint16_t>(packet.size()));
        if (send(fd, &length, 2, 0) == 2 &&
            send(fd, packet.data(), packet.size(), 0) == static_cast<ssize_t>(packet.size())) {
          uint16_t answer_length = 0;
          if (recv(fd, &answer_length, 2, MSG_WAITALL) == 2) {
            answer_length = ntohs(answer_length);
            answer->assign(answer_length, 0);
            ok = recv(fd, answer->data(), answer_length, MSG_WAITALL) == answer_length;
          }
        }
      } else {
        if (send(fd, packet.data(), packet.size(), 0) == static_cast<ssize_t>(packet.size())) {
          answer->assign(65535, 0);
          ssize_t n = recv(fd, answer->data(), answer->size(), 0);
          if (n >= 12) {
            answer->resize(static_cast<size_t>(n));
            ok = true;
          }
        }
      }
    }
    {
      std::lock_guard<std::mutex> lock(query->mutex);
      query->active = -1;
    }
    close(fd);
  }
  freeaddrinfo(list);
  return ok;
}

void DnsWorker(std::shared_ptr<DnsQuery> query, uint32_t if_index, std::vector<uint8_t> packet,
               uint32_t flags) {
  std::vector<uint8_t> answer;
  int error = -EIO;
  std::vector<std::string> servers = Nameservers();
  bool single = (flags & 1) != 0;  // ANDROID_RESOLV_NO_RETRY
  size_t count = single ? std::min(servers.size(), size_t{1}) : servers.size();
  int attempts = single ? 1 : 3;
  for (int attempt = 0; attempt < attempts && error != 0 && !query->cancelled.load(); ++attempt) {
    for (size_t i = 0; i < count && !query->cancelled.load(); ++i) {
      if (DnsExchange(query, servers[i], if_index, packet, false, &answer)) {
        error = 0;
        if (answer.size() >= 3 && (answer[2] & 2) != 0) {
          std::vector<uint8_t> tcp_answer;
          if (DnsExchange(query, servers[i], if_index, packet, true, &tcp_answer)) {
            answer = tcp_answer;
          }
        }
        break;
      }
    }
  }
  {
    std::lock_guard<std::mutex> lock(query->mutex);
    query->error = query->cancelled.load() ? -ECANCELED : error;
    query->answer = answer;
  }
  uint8_t complete = 1;
  host::write()(query->writer, &complete, 1);
  host::close()(query->writer);
  query->writer = -1;
}

int StartDnsQuery(uint32_t if_index, std::vector<uint8_t> packet, uint32_t flags) {
  int pair[2];
  using Fn = int (*)(int, int, int, int*);
  static Fn fn = host::Resolve<Fn>("socketpair");
  if (fn(AF_UNIX, SOCK_STREAM, 0, pair) < 0) return -EIO;
  auto query = std::make_shared<DnsQuery>();
  query->writer = pair[1];
  RegisterOfd(pair[0], O_RDONLY);
  {
    std::lock_guard<std::mutex> lock(g_queries_mutex);
    g_queries[pair[0]] = query;
  }
  std::thread(DnsWorker, query, if_index, std::move(packet), flags).detach();
  return pair[0];
}

bool ValidDnsName(const char* name) {
  size_t length = strlen(name);
  if (length == 0 || length > 253) return false;
  size_t label = 0;
  for (size_t i = 0; i <= length; ++i) {
    if (i == length || name[i] == '.') {
      if (label == 0 && i != length) return false;
      if (label > 63) return false;
      label = 0;
    } else {
      ++label;
    }
  }
  return true;
}

}  // namespace
}  // namespace gesher

extern "C" {

int gesher_res_nsend(uint32_t if_index, const uint8_t* query, size_t length, uint32_t flags) {
  if (query == nullptr || length < 12 || length > 65535 || (flags & ~7U) != 0 ||
      (query[2] & 0x80)) {
    return -EINVAL;
  }
  if (!gesher_inet_allowed()) return -EACCES;
  return gesher::StartDnsQuery(if_index, std::vector<uint8_t>(query, query + length), flags);
}

int gesher_res_nquery(uint32_t if_index, const char* name, int dns_class, int type,
                      uint32_t flags) {
  if (name == nullptr || *name == 0 || dns_class < 1 || dns_class > 65535 || type < 1 ||
      type > 65535) {
    return -EINVAL;
  }
  if (!gesher::ValidDnsName(name)) return -EINVAL;
  if ((flags & ~7U) != 0) return -EINVAL;
  if (!gesher_inet_allowed()) return -EACCES;
  std::vector<uint8_t> packet(12, 0);
  arc4random_buf(packet.data(), 2);
  packet[2] = 1;  // Recursion desired.
  packet[5] = 1;  // One question.
  const char* label = name;
  while (*label != '\0') {
    const char* dot = strchr(label, '.');
    size_t label_length = dot != nullptr ? static_cast<size_t>(dot - label) : strlen(label);
    packet.push_back(static_cast<uint8_t>(label_length));
    packet.insert(packet.end(), label, label + label_length);
    if (dot == nullptr) break;
    label = dot + 1;
  }
  packet.push_back(0);
  packet.push_back(static_cast<uint8_t>(type >> 8));
  packet.push_back(static_cast<uint8_t>(type & 0xff));
  packet.push_back(static_cast<uint8_t>(dns_class >> 8));
  packet.push_back(static_cast<uint8_t>(dns_class & 0xff));
  return gesher::StartDnsQuery(if_index, std::move(packet), flags);
}

int gesher_res_nresult(int fd, int* rcode, uint8_t* answer, size_t capacity) {
  std::shared_ptr<gesher::DnsQuery> query;
  {
    std::lock_guard<std::mutex> lock(gesher::g_queries_mutex);
    auto found = gesher::g_queries.find(fd);
    if (found == gesher::g_queries.end()) return -EBADF;
    query = found->second;
    gesher::g_queries.erase(found);
  }
  uint8_t complete = 0;
  int error = 0;
  if (rcode == nullptr || answer == nullptr) {
    error = -EINVAL;
  } else if (gesher::host::read()(fd, &complete, 1) != 1) {
    error = -EIO;
  }
  close(fd);
  if (error != 0) return error;
  std::lock_guard<std::mutex> lock(query->mutex);
  if (query->error != 0) return query->error;
  if (query->answer.size() < 12) return -EIO;
  *rcode = query->answer[3] & 0x0f;
  size_t copy = std::min(capacity, query->answer.size());
  memcpy(answer, query->answer.data(), copy);
  return static_cast<int>(query->answer.size());
}

void gesher_res_cancel(int fd) {
  std::shared_ptr<gesher::DnsQuery> query;
  {
    std::lock_guard<std::mutex> lock(gesher::g_queries_mutex);
    auto found = gesher::g_queries.find(fd);
    if (found == gesher::g_queries.end()) return;
    query = found->second;
    gesher::g_queries.erase(found);
  }
  query->cancelled.store(true);
  {
    std::lock_guard<std::mutex> lock(query->mutex);
    if (query->active >= 0) shutdown(query->active, SHUT_RDWR);
  }
  close(fd);
}

}  // extern "C"
