// gesher-base: sockets on Darwin. The guest fd is the host socket fd, so
// read/write/close/dup/poll work natively; this layer translates Linux's
// constants and layouts (families, sockopts, msg flags, sockaddr and cmsg
// shapes) and carries Android's INTERNET permission (ADR 0009). Abstract
// AF_UNIX names, which Darwin lacks, map to files under a private temp
// directory.
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../internal.h"
#include "../storage_policy.h"
#include "../ofd_internal.h"
#include "host_libc.h"
#include "flags_darwin.h"

extern "C" {
#include <gesher/inet.h>
#include <linux/netlink.h>
}

namespace gesher {
namespace {

// Darwin host values (sys/socket.h, netinet/*.h); the shadow headers speak
// Linux's.
constexpr int kHostAfInet6 = 30;
constexpr int kHostSolLocal = 0;
constexpr int kHostLocalCreds = 0x0001;
constexpr int kHostLocalPeercred = 0x0002;
constexpr int kHostScmCreds = 0x03;
constexpr int kHostScmTimestamp = 0x02;
constexpr int kHostSoNosigpipe = 0x1022;

void AbstractReleaseRef(const std::string& path);
void AbstractAddRef(const std::string& path);

struct SocketState {
  int domain = 0;
  int type = 0;
  int protocol = 0;
  std::string abstract_name;   // guest abstract name (without leading NUL), if bound
  std::string abstract_path;   // host file for it, unlinked at last close
  ~SocketState() {
    if (!abstract_path.empty()) AbstractReleaseRef(abstract_path);
  }
};

std::mutex g_mutex;
std::map<int, std::shared_ptr<SocketState>> g_sockets;

std::shared_ptr<SocketState> LookupSocket(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_sockets.find(fd);
  return it == g_sockets.end() ? nullptr : it->second;
}

int HostFamily(int domain) {
  switch (domain) {
    case AF_UNSPEC: return AF_UNSPEC;
    case AF_UNIX: return AF_UNIX;
    case AF_INET: return AF_INET;
    case AF_INET6: return kHostAfInet6;
    default: return -1;
  }
}

int GuestFamily(int host_family) {
  switch (host_family) {
    case AF_UNSPEC: return AF_UNSPEC;
    case AF_UNIX: return AF_UNIX;
    case AF_INET: return AF_INET;
    case kHostAfInet6: return AF_INET6;
    default: return host_family;
  }
}

std::string AbstractDir() {
  const char* tmp = getenv("TMPDIR");
  std::string dir = (tmp != nullptr ? tmp : "/tmp");
  dir += "/gesher-abstract-" + std::to_string(getuid());
  host::mkdir()(dir.c_str(), 0700);
  return dir;
}

std::string AbstractPath(const std::string& name) {
  // Two independent FNV-1a hashes: a 128-bit name for up to 107 guest bytes.
  auto fnv = [](const std::string& s, uint64_t seed) {
    uint64_t h = seed;
    for (unsigned char c : s) {
      h ^= c;
      h *= 1099511628211ULL;
    }
    return h;
  };
  char hex[40];
  snprintf(hex, sizeof(hex), "%016llx%016llx",
           static_cast<unsigned long long>(fnv(name, 1469598103934665603ULL)),
           static_cast<unsigned long long>(fnv(name, 1099511628211ULL)));
  return AbstractDir() + "/" + hex;
}

std::string AbstractRefPath(const std::string& path) {
  return path + ".ref-" + std::to_string(getpid());
}

void AbstractAddRef(const std::string& path) {
  std::string ref = AbstractRefPath(path);
  int fd = host::open()(ref.c_str(), O_WRONLY | O_CREAT, 0600);
  if (fd >= 0) host::close()(fd);
}

void AbstractReleaseRef(const std::string& path) {
  host::unlink()(AbstractRefPath(path).c_str());
  // Unlink the socket file only when no process holds a reference.
  std::string dir = AbstractDir();
  std::string base = path.substr(path.rfind('/') + 1);
  std::string prefix = base + ".ref-";
  using OpendirFn = void* (*)(const char*);
  using ReaddirFn = void* (*)(void*);
  using ClosedirFn = int (*)(void*);
  static OpendirFn opendir_fn = host::Resolve<OpendirFn>("opendir");
  static ReaddirFn readdir_fn = host::Resolve<ReaddirFn>("readdir");
  static ClosedirFn closedir_fn = host::Resolve<ClosedirFn>("closedir");
  void* handle = opendir_fn(dir.c_str());
  bool any_ref = false;
  if (handle != nullptr) {
    struct HostDirent {
      uint64_t d_ino;
      uint64_t d_seekoff;
      uint16_t d_reclen;
      uint16_t d_namlen;
      uint8_t d_type;
      char d_name[1024];
    };
    while (void* raw = readdir_fn(handle)) {
      const auto* entry = static_cast<const HostDirent*>(raw);
      std::string name(entry->d_name, entry->d_namlen);
      if (name.rfind(prefix, 0) == 0) {
        any_ref = true;
        break;
      }
    }
    closedir_fn(handle);
  }
  if (!any_ref) host::unlink()(path.c_str());
}

struct HostAddress {
  unsigned char bytes[128];
  socklen_t length = 0;
};

struct HostSockaddrUn {
  unsigned char sun_len;
  unsigned char sun_family;
  char sun_path[104];
};

// Guest sockaddr -> host sockaddr. Returns false with errno set.
bool ToHostAddress(const struct sockaddr* guest, socklen_t guest_len, HostAddress* out,
                   bool binding, std::string* abstract_name) {
  if (guest == nullptr || guest_len < sizeof(sa_family_t)) {
    errno = EINVAL;
    return false;
  }
  memset(out->bytes, 0, sizeof(out->bytes));
  switch (guest->sa_family) {
    case AF_UNSPEC:
      out->bytes[0] = sizeof(sa_family_t);
      out->bytes[1] = AF_UNSPEC;
      out->length = sizeof(sa_family_t);
      return true;
    case AF_INET: {
      if (guest_len < sizeof(struct sockaddr_in)) {
        errno = EINVAL;
        return false;
      }
      memcpy(out->bytes, guest, sizeof(struct sockaddr_in));
      out->bytes[0] = sizeof(struct sockaddr_in);
      out->bytes[1] = AF_INET;
      out->length = sizeof(struct sockaddr_in);
      return true;
    }
    case AF_INET6: {
      if (guest_len < sizeof(struct sockaddr_in6)) {
        errno = EINVAL;
        return false;
      }
      memcpy(out->bytes, guest, sizeof(struct sockaddr_in6));
      out->bytes[0] = sizeof(struct sockaddr_in6);
      out->bytes[1] = kHostAfInet6;
      out->length = sizeof(struct sockaddr_in6);
      return true;
    }
    case AF_UNIX: {
      const auto* un = reinterpret_cast<const struct sockaddr_un*>(guest);
      socklen_t path_len = guest_len > offsetof(struct sockaddr_un, sun_path)
                               ? guest_len - offsetof(struct sockaddr_un, sun_path)
                               : 0;
      auto* host_un = reinterpret_cast<HostSockaddrUn*>(out->bytes);
      host_un->sun_family = AF_UNIX;
      std::string host_path;
      if (path_len > 0 && un->sun_path[0] == '\0') {
        // Abstract name: bytes after the leading NUL, up to guest_len.
        std::string name(un->sun_path + 1, path_len - 1);
        while (!name.empty() && name.back() == '\0') name.pop_back();
        host_path = AbstractPath(name);
        if (abstract_name != nullptr) *abstract_name = name;
      } else {
        std::string path(un->sun_path, strnlen(un->sun_path, path_len));
        HostPath mapped;
        switch (MapPath(path.c_str(), &mapped)) {
          case PathKind::kFile:
            if (!CheckExternalStorageAccess(mapped, binding ? AccessKind::kWrite
                                                              : AccessKind::kRead)) {
              return false;
            }
            host_path = mapped;
            break;
          case PathKind::kMissing:
            errno = ENOENT;
            return false;
          default:
            errno = binding ? EADDRINUSE : ECONNREFUSED;
            return false;
        }
      }
      if (host_path.size() >= sizeof(host_un->sun_path)) {
        errno = ENAMETOOLONG;
        return false;
      }
      memcpy(host_un->sun_path, host_path.data(), host_path.size());
      out->length = static_cast<socklen_t>(offsetof(HostSockaddrUn, sun_path) +
                                           host_path.size() + 1);
      host_un->sun_len = static_cast<unsigned char>(out->length);
      return true;
    }
    default:
      errno = EAFNOSUPPORT;
      return false;
  }
}

// Host sockaddr -> guest sockaddr.
void FromHostAddress(const unsigned char* host, socklen_t host_len, struct sockaddr* guest,
                     socklen_t* guest_len, const std::shared_ptr<SocketState>& state) {
  if (guest == nullptr || guest_len == nullptr) return;
  socklen_t capacity = *guest_len;
  int host_family = host_len >= 2 ? host[1] : AF_UNSPEC;
  if (host_family == AF_UNIX && state != nullptr && !state->abstract_name.empty()) {
    auto* un = reinterpret_cast<struct sockaddr_un*>(guest);
    size_t need = offsetof(struct sockaddr_un, sun_path) + 1 + state->abstract_name.size();
    size_t copy = need < capacity ? need : capacity;
    memset(guest, 0, copy);
    un->sun_family = AF_UNIX;
    if (copy > offsetof(struct sockaddr_un, sun_path) + 1) {
      memcpy(un->sun_path + 1, state->abstract_name.data(),
             copy - offsetof(struct sockaddr_un, sun_path) - 1);
    }
    *guest_len = static_cast<socklen_t>(need);
    return;
  }
  socklen_t copy = host_len < capacity ? host_len : capacity;
  memcpy(guest, host, copy);
  guest->sa_family = static_cast<sa_family_t>(GuestFamily(host_family));
  if (host_family == AF_UNIX && copy > offsetof(struct sockaddr_un, sun_path)) {
    // Host sun_path starts one byte later than the guest's; shift it back.
    memmove(reinterpret_cast<struct sockaddr_un*>(guest)->sun_path,
            reinterpret_cast<const HostSockaddrUn*>(host)->sun_path,
            copy - offsetof(struct sockaddr_un, sun_path));
  }
  *guest_len = host_len;
}

int HostMsgFlags(int flags) {
  int host = 0;
  if (flags & MSG_OOB) host |= 0x1;
  if (flags & MSG_PEEK) host |= 0x2;
  if (flags & MSG_DONTROUTE) host |= 0x4;
  if (flags & MSG_EOR) host |= 0x8;
  if (flags & MSG_TRUNC) host |= 0x10;
  if (flags & MSG_CTRUNC) host |= 0x20;
  if (flags & MSG_WAITALL) host |= 0x40;
  if (flags & MSG_DONTWAIT) host |= 0x80;
  // MSG_NOSIGNAL: SO_NOSIGPIPE is set on every socket. MSG_MORE and
  // MSG_CONFIRM have no Darwin equivalent and are hints.
  return host;
}

int GuestMsgFlags(int host_flags) {
  int guest = 0;
  if (host_flags & 0x1) guest |= MSG_OOB;
  if (host_flags & 0x2) guest |= MSG_PEEK;
  if (host_flags & 0x4) guest |= MSG_DONTROUTE;
  if (host_flags & 0x8) guest |= MSG_EOR;
  if (host_flags & 0x10) guest |= MSG_TRUNC;
  if (host_flags & 0x20) guest |= MSG_CTRUNC;
  if (host_flags & 0x40) guest |= MSG_WAITALL;
  return guest;
}

}  // namespace

bool IsSocketFd(int fd) { return LookupSocket(fd) != nullptr; }

int RegisterSocketFd(int fd) {
  RegisterOfd(fd, O_RDWR);
  RegisterMemfdIfSealed(fd, fd);
  int sock_type = 0;
  unsigned int opt_len = sizeof(sock_type);
  if (host::getsockopt()(fd, SOL_SOCKET, 0x1008 /* SO_TYPE */, &sock_type, &opt_len) == 0) {
    int domain = AF_UNSPEC;
    unsigned char name_bytes[128];
    socklen_t name_len = sizeof(name_bytes);
    using Fn = int (*)(int, struct sockaddr*, socklen_t*);
    static Fn getsockname_fn = host::Resolve<Fn>("getsockname");
    if (getsockname_fn(fd, reinterpret_cast<struct sockaddr*>(name_bytes), &name_len) == 0 &&
        name_len >= 2) {
      domain = GuestFamily(name_bytes[1]);
    }
    RegisterSocket(fd, domain, sock_type, 0);
  }
  return fd;
}

void RegisterSocket(int fd, int domain, int type, int protocol) {
  auto state = std::make_shared<SocketState>();
  state->domain = domain;
  state->type = type;
  state->protocol = protocol;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_sockets[fd] = state;
}

void ForgetSocket(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_sockets.erase(fd);
}

void CopySocketRegistration(int from, int to) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_sockets.find(from);
  if (it != g_sockets.end()) {
    g_sockets[to] = it->second;
  } else {
    g_sockets.erase(to);
  }
}

bool IsSocket(int fd) { return LookupSocket(fd) != nullptr; }

}  // namespace gesher

extern "C" {

int gesher_is_socket(int fd) { return gesher::IsSocket(fd) ? 1 : 0; }

namespace {

std::atomic<int> g_inet_allowed{-1};

int RegisterNewSocket(int fd, int domain, int type, int protocol, bool nonblocking) {
  int one = 1;
  gesher::host::setsockopt()(fd, SOL_SOCKET, gesher::kHostSoNosigpipe, &one, sizeof(one));
  gesher::RegisterOfd(fd, O_RDWR | (nonblocking ? O_NONBLOCK : 0));
  if (nonblocking) gesher::host::fcntl()(fd, F_SETFL, gesher::darwin_flags::kHostNonblock);
  gesher::RegisterSocket(fd, domain, type, protocol);
  return fd;
}

}  // namespace

void gesher_set_inet_allowed(int allowed) { g_inet_allowed = allowed ? 1 : 0; }

int gesher_inet_allowed(void) {
  int allowed = g_inet_allowed.load();
  if (allowed < 0) {
    const char* env = getenv("GESHER_INET");
    allowed = env != nullptr && strcmp(env, "0") == 0 ? 0 : 1;
    int expected = -1;
    g_inet_allowed.compare_exchange_strong(expected, allowed);
    allowed = g_inet_allowed.load();
  }
  return allowed;
}

int gesher_bind_socket_interface(int fd, uint32_t if_index) {
  auto state = gesher::LookupSocket(fd);
  if (state == nullptr) return EBADF;
  int level = state->domain == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
  int name = state->domain == AF_INET6 ? 125 /* IPV6_BOUND_IF */ : 25 /* IP_BOUND_IF */;
  unsigned int value = if_index;
  if (gesher::host::setsockopt()(fd, level, name, &value, sizeof(value)) < 0) return gesher::ErrnoFromHost(errno);
  return 0;
}

int gesher_socket_interface(int fd, uint32_t* if_index) {
  if (if_index == nullptr) return EINVAL;
  auto state = gesher::LookupSocket(fd);
  if (state == nullptr) return EBADF;
  int level = state->domain == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
  int name = state->domain == AF_INET6 ? 125 : 25;
  unsigned int value = 0;
  socklen_t len = sizeof(value);
  if (gesher::host::getsockopt()(fd, level, name, &value, &len) < 0) return gesher::ErrnoFromHost(errno);
  *if_index = value;
  return 0;
}

int gesher_set_process_interface(uint32_t) {
  // Process-wide interface binding is a Windows routing construct; Darwin
  // binds per socket (gesher_bind_socket_interface). Accepted as a no-op so
  // the system server's policy call does not fail app startup.
  return 0;
}

uint32_t gesher_process_interface(void) { return 0; }

int socket(int domain, int type, int protocol) {
  if (domain == AF_NETLINK) {
    int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (base_type != SOCK_RAW && base_type != SOCK_DGRAM) {
      errno = (base_type == SOCK_STREAM || base_type == SOCK_SEQPACKET || base_type == SOCK_RDM ||
               base_type == SOCK_PACKET)
                  ? ESOCKTNOSUPPORT
                  : EINVAL;
      return -1;
    }
    if (protocol != NETLINK_ROUTE) {
      errno = EPROTONOSUPPORT;
      return -1;
    }
    int fd = gesher::CreateNetlinkSocket(base_type, (type & SOCK_NONBLOCK) != 0);
    if (fd >= 0 && (type & SOCK_CLOEXEC)) gesher::host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
    return fd;
  }
  int host_family = gesher::HostFamily(domain);
  if (host_family < 0) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  if ((domain == AF_INET || domain == AF_INET6) && !gesher_inet_allowed()) {
    errno = EACCES;
    return -1;
  }
  int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM && base_type != SOCK_RAW &&
      base_type != SOCK_RDM && base_type != SOCK_SEQPACKET) {
    errno = EINVAL;
    return -1;
  }
  using Fn = int (*)(int, int, int);
  static Fn fn = gesher::host::Resolve<Fn>("socket");
  int fd = fn(host_family, base_type, protocol);
  if (fd < 0) return gesher::FailWithLastError();
  if (type & SOCK_CLOEXEC) gesher::host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  return RegisterNewSocket(fd, domain, base_type, protocol, (type & SOCK_NONBLOCK) != 0);
}

int socketpair(int domain, int type, int protocol, int fds[2]) {
  int host_family = gesher::HostFamily(domain);
  if (host_family < 0) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
  using Fn = int (*)(int, int, int, int*);
  static Fn fn = gesher::host::Resolve<Fn>("socketpair");
  int pair[2];
  if (fn(host_family, base_type, protocol, pair) < 0) return gesher::FailWithLastError();
  for (int i = 0; i < 2; ++i) {
    if (type & SOCK_CLOEXEC) gesher::host::fcntl()(pair[i], F_SETFD, FD_CLOEXEC);
    RegisterNewSocket(pair[i], domain, base_type, protocol, (type & SOCK_NONBLOCK) != 0);
    fds[i] = pair[i];
  }
  return 0;
}

int bind(int fd, const struct sockaddr* addr, socklen_t len) {
  if (gesher::IsNetlink(fd)) return gesher::NetlinkBind(fd, addr, len);
  auto state = gesher::LookupSocket(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  gesher::HostAddress host;
  std::string abstract_name;
  if (!gesher::ToHostAddress(addr, len, &host, true, &abstract_name)) return -1;
  using Fn = int (*)(int, const struct sockaddr*, socklen_t);
  static Fn fn = gesher::host::Resolve<Fn>("bind");
  if (fn(fd, reinterpret_cast<const struct sockaddr*>(host.bytes), host.length) < 0) {
    return gesher::FailWithLastError();
  }
  if (!abstract_name.empty()) {
    state->abstract_name = abstract_name;
    state->abstract_path = gesher::AbstractPath(abstract_name);
    gesher::AbstractAddRef(state->abstract_path);
  }
  return 0;
}

int connect(int fd, const struct sockaddr* addr, socklen_t len) {
  if (gesher::IsNetlink(fd)) return gesher::NetlinkConnect(fd, addr, len);
  auto state = gesher::LookupSocket(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  gesher::HostAddress host;
  if (!gesher::ToHostAddress(addr, len, &host, false, nullptr)) return -1;
  using Fn = int (*)(int, const struct sockaddr*, socklen_t);
  static Fn fn = gesher::host::Resolve<Fn>("connect");
  if (fn(fd, reinterpret_cast<const struct sockaddr*>(host.bytes), host.length) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int listen(int fd, int backlog) {
  using Fn = int (*)(int, int);
  static Fn fn = gesher::host::Resolve<Fn>("listen");
  if (fn(fd, backlog) < 0) return gesher::FailWithLastError();
  return 0;
}

int accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags) {
  using Fn = int (*)(int, struct sockaddr*, socklen_t*);
  static Fn fn = gesher::host::Resolve<Fn>("accept");
  unsigned char host_addr[128];
  socklen_t host_len = sizeof(host_addr);
  int accepted = fn(fd, reinterpret_cast<struct sockaddr*>(host_addr), &host_len);
  if (accepted < 0) return gesher::FailWithLastError();
  auto state = gesher::LookupSocket(fd);
  int domain = state != nullptr ? state->domain : AF_UNSPEC;
  int type = state != nullptr ? state->type : SOCK_STREAM;
  int protocol = state != nullptr ? state->protocol : 0;
  if (flags & SOCK_CLOEXEC) gesher::host::fcntl()(accepted, F_SETFD, FD_CLOEXEC);
  RegisterNewSocket(accepted, domain, type, protocol, (flags & SOCK_NONBLOCK) != 0);
  gesher::FromHostAddress(host_addr, host_len, addr, len,
                          nullptr);
  return accepted;
}

int accept(int fd, struct sockaddr* addr, socklen_t* len) { return accept4(fd, addr, len, 0); }

int getsockname(int fd, struct sockaddr* addr, socklen_t* len) {
  if (gesher::IsNetlink(fd)) return gesher::NetlinkGetName(fd, addr, len, false);
  using Fn = int (*)(int, struct sockaddr*, socklen_t*);
  static Fn fn = gesher::host::Resolve<Fn>("getsockname");
  unsigned char host_addr[128];
  socklen_t host_len = sizeof(host_addr);
  if (fn(fd, reinterpret_cast<struct sockaddr*>(host_addr), &host_len) < 0) {
    return gesher::FailWithLastError();
  }
  gesher::FromHostAddress(host_addr, host_len, addr, len,
                          gesher::LookupSocket(fd));
  return 0;
}

int getpeername(int fd, struct sockaddr* addr, socklen_t* len) {
  if (gesher::IsNetlink(fd)) return gesher::NetlinkGetName(fd, addr, len, true);
  using Fn = int (*)(int, struct sockaddr*, socklen_t*);
  static Fn fn = gesher::host::Resolve<Fn>("getpeername");
  unsigned char host_addr[128];
  socklen_t host_len = sizeof(host_addr);
  if (fn(fd, reinterpret_cast<struct sockaddr*>(host_addr), &host_len) < 0) {
    return gesher::FailWithLastError();
  }
  gesher::FromHostAddress(host_addr, host_len, addr, len,
                          nullptr);
  return 0;
}

int shutdown(int fd, int how) {
  using Fn = int (*)(int, int);
  static Fn fn = gesher::host::Resolve<Fn>("shutdown");
  if (fn(fd, how) < 0) return gesher::FailWithLastError();
  return 0;
}

}  // extern "C"

namespace gesher {
namespace {

// Host cmsghdr: socklen_t len, int level, int type; data aligned to 4.
struct HostCmsghdr {
  unsigned int cmsg_len;
  int cmsg_level;
  int cmsg_type;
};

size_t HostCmsgAlign(size_t len) { return (len + 3) & ~size_t{3}; }

struct HostCred {
  pid_t cmcred_pid;
  uid_t cmcred_uid;
  uid_t cmcred_euid;
  gid_t cmcred_gid;
  short cmcred_ngroups;
  gid_t cmcred_groups[16];
};

// Guest control buffer -> host control buffer. SCM_CREDENTIALS is dropped
// (Darwin attaches real credentials when the receiver set LOCAL_CREDS, as
// Linux ignores sender-supplied ones). Returns false with errno set.
bool ToHostControl(const struct msghdr* guest, std::vector<unsigned char>* host) {
  host->clear();
  if (guest->msg_control == nullptr || guest->msg_controllen == 0) return true;
  const auto* cmsg = reinterpret_cast<const struct cmsghdr*>(guest->msg_control);
  size_t remaining = guest->msg_controllen;
  while (remaining >= sizeof(struct cmsghdr)) {
    if (cmsg->cmsg_len < sizeof(struct cmsghdr) || cmsg->cmsg_len > remaining) {
      errno = EINVAL;
      return false;
    }
    const unsigned char* data = CMSG_DATA(cmsg);
    size_t data_len = cmsg->cmsg_len - CMSG_ALIGN(sizeof(struct cmsghdr));
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
      size_t space = HostCmsgAlign(sizeof(HostCmsghdr)) + HostCmsgAlign(data_len);
      size_t at = host->size();
      host->resize(at + space, 0);
      auto* host_cmsg = reinterpret_cast<HostCmsghdr*>(host->data() + at);
      host_cmsg->cmsg_len = static_cast<unsigned int>(sizeof(HostCmsghdr) + data_len);
      host_cmsg->cmsg_level = SOL_SOCKET;
      host_cmsg->cmsg_type = SCM_RIGHTS;
      memcpy(host->data() + at + HostCmsgAlign(sizeof(HostCmsghdr)), data, data_len);
    } else if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_CREDENTIALS) {
      // Dropped: the kernel supplies real credentials on both systems.
    } else {
      errno = EOPNOTSUPP;
      return false;
    }
    size_t advance = CMSG_ALIGN(cmsg->cmsg_len);
    if (advance >= remaining) break;
    cmsg = reinterpret_cast<const struct cmsghdr*>(reinterpret_cast<const unsigned char*>(cmsg) + advance);
    remaining -= advance;
  }
  return true;
}

// Host control buffer -> guest control buffer. Received fds are registered
// (OFD, socket, memfd) and get FD_CLOEXEC when MSG_CMSG_CLOEXEC was asked.
void FromHostControl(const unsigned char* host, size_t host_len, struct msghdr* guest,
                     bool cloexec) {
  if (guest->msg_control == nullptr || guest->msg_controllen == 0) return;
  auto* out = reinterpret_cast<unsigned char*>(guest->msg_control);
  size_t capacity = guest->msg_controllen;
  size_t written = 0;
  size_t at = 0;
  while (at + sizeof(HostCmsghdr) <= host_len) {
    const auto* host_cmsg = reinterpret_cast<const HostCmsghdr*>(host + at);
    if (host_cmsg->cmsg_len < sizeof(HostCmsghdr)) break;
    const unsigned char* data = host + at + HostCmsgAlign(sizeof(HostCmsghdr));
    size_t data_len = host_cmsg->cmsg_len - sizeof(HostCmsghdr);
    int level = -1;
    int type = -1;
    std::vector<unsigned char> payload;
    if (host_cmsg->cmsg_level == SOL_SOCKET && host_cmsg->cmsg_type == SCM_RIGHTS) {
      level = SOL_SOCKET;
      type = SCM_RIGHTS;
      payload.assign(data, data + data_len);
      size_t count = data_len / sizeof(int);
      for (size_t i = 0; i < count; ++i) {
        int fd;
        memcpy(&fd, payload.data() + i * sizeof(int), sizeof(int));
        RegisterOfd(fd, O_RDWR);
        RegisterMemfdIfSealed(fd, fd);
        int sock_type = 0;
        unsigned int opt_len = sizeof(sock_type);
        if (host::getsockopt()(fd, SOL_SOCKET, 0x1008 /* SO_TYPE */, &sock_type, &opt_len) == 0) {
          int domain = AF_UNSPEC;
          unsigned char name_bytes[128];
          socklen_t name_len = sizeof(name_bytes);
          using Fn = int (*)(int, struct sockaddr*, socklen_t*);
          static Fn getsockname_fn = host::Resolve<Fn>("getsockname");
          if (getsockname_fn(fd, reinterpret_cast<struct sockaddr*>(name_bytes), &name_len) == 0 &&
              name_len >= 2) {
            domain = GuestFamily(name_bytes[1]);
          }
          RegisterSocket(fd, domain, sock_type, 0);
        }
        if (cloexec) host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
      }
    } else if (host_cmsg->cmsg_level == SOL_SOCKET && host_cmsg->cmsg_type == kHostScmCreds) {
      level = SOL_SOCKET;
      type = SCM_CREDENTIALS;
      HostCred cred{};
      memcpy(&cred, data, data_len < sizeof(cred) ? data_len : sizeof(cred));
      struct ucred guest_cred{};
      guest_cred.pid = cred.cmcred_pid;
      guest_cred.uid = cred.cmcred_uid;
      guest_cred.gid = cred.cmcred_gid;
      payload.assign(reinterpret_cast<unsigned char*>(&guest_cred),
                     reinterpret_cast<unsigned char*>(&guest_cred) + sizeof(guest_cred));
    } else if (host_cmsg->cmsg_level == SOL_SOCKET && host_cmsg->cmsg_type == kHostScmTimestamp) {
      level = SOL_SOCKET;
      type = SO_TIMESTAMP;
      payload.assign(data, data + data_len);
    }
    if (level >= 0) {
      size_t need = CMSG_SPACE(payload.size());
      if (written + need <= capacity) {
        auto* guest_cmsg = reinterpret_cast<struct cmsghdr*>(out + written);
        guest_cmsg->cmsg_len = CMSG_LEN(payload.size());
        guest_cmsg->cmsg_level = level;
        guest_cmsg->cmsg_type = type;
        memcpy(CMSG_DATA(guest_cmsg), payload.data(), payload.size());
        written += need;
      } else {
        guest->msg_flags |= MSG_CTRUNC;
      }
    }
    at += HostCmsgAlign(host_cmsg->cmsg_len);
  }
  guest->msg_controllen = written;
}

}  // namespace
}  // namespace gesher

extern "C" {

struct cmsghdr* __cmsg_nxthdr(struct msghdr* mhdr, struct cmsghdr* cmsg) {
  if (cmsg == nullptr) return nullptr;
  size_t advance = CMSG_ALIGN(cmsg->cmsg_len);
  auto* next = reinterpret_cast<unsigned char*>(cmsg) + advance;
  auto* end = reinterpret_cast<unsigned char*>(mhdr->msg_control) + mhdr->msg_controllen;
  if (next + sizeof(struct cmsghdr) > end) return nullptr;
  return reinterpret_cast<struct cmsghdr*>(next);
}

ssize_t sendmsg(int fd, const struct msghdr* msg, int flags) {
  if (gesher::IsNetlink(fd)) return gesher::NetlinkSend(fd, msg, flags);
  if (flags & MSG_ERRQUEUE) {
    errno = EINVAL;
    return -1;
  }
  gesher::HostAddress host_addr;
  bool has_addr = msg->msg_name != nullptr && msg->msg_namelen > 0;
  if (has_addr && !gesher::ToHostAddress(static_cast<const struct sockaddr*>(msg->msg_name),
                                          msg->msg_namelen, &host_addr, false, nullptr)) {
    return -1;
  }
  std::vector<unsigned char> host_control;
  if (!gesher::ToHostControl(msg, &host_control)) return -1;
  struct msghdr host_msg{};
  host_msg.msg_name = has_addr ? host_addr.bytes : nullptr;
  host_msg.msg_namelen = has_addr ? host_addr.length : 0;
  host_msg.msg_iov = msg->msg_iov;
  host_msg.msg_iovlen = msg->msg_iovlen;
  host_msg.msg_control = host_control.empty() ? nullptr : host_control.data();
  host_msg.msg_controllen = host_control.size();
  using Fn = ssize_t (*)(int, const struct msghdr*, int);
  static Fn fn = gesher::host::Resolve<Fn>("sendmsg");
  ssize_t n = fn(fd, &host_msg, gesher::HostMsgFlags(flags));
  if (n < 0) return gesher::FailWithLastError();
  return n;
}

ssize_t recvmsg(int fd, struct msghdr* msg, int flags) {
  if (gesher::IsNetlink(fd)) {
    // The guest end is a datagram socketpair; read it and report the
    // kernel as the sender.
    struct msghdr host_msg{};
    host_msg.msg_iov = msg->msg_iov;
    host_msg.msg_iovlen = msg->msg_iovlen;
    using Fn = ssize_t (*)(int, struct msghdr*, int);
    static Fn fn = gesher::host::Resolve<Fn>("recvmsg");
    ssize_t n = fn(fd, &host_msg, gesher::HostMsgFlags(flags));
    if (n < 0) return gesher::FailWithLastError();
    msg->msg_flags = gesher::GuestMsgFlags(host_msg.msg_flags);
    msg->msg_controllen = 0;
    if (msg->msg_name != nullptr && msg->msg_namelen > 0) {
      gesher::NetlinkGetName(fd, static_cast<struct sockaddr*>(msg->msg_name), &msg->msg_namelen,
                             true);
    }
    return n;
  }
  if (flags & MSG_ERRQUEUE) {
    errno = EAGAIN;  // no error queue on Darwin: it is always empty
    return -1;
  }
  std::vector<unsigned char> host_control;
  if (msg->msg_control != nullptr && msg->msg_controllen > 0) {
    host_control.assign(msg->msg_controllen + 256, 0);
  }
  unsigned char host_addr[128];
  struct msghdr host_msg{};
  host_msg.msg_name = msg->msg_name != nullptr ? host_addr : nullptr;
  host_msg.msg_namelen = msg->msg_name != nullptr ? sizeof(host_addr) : 0;
  host_msg.msg_iov = msg->msg_iov;
  host_msg.msg_iovlen = msg->msg_iovlen;
  host_msg.msg_control = host_control.empty() ? nullptr : host_control.data();
  host_msg.msg_controllen = host_control.size();
  using Fn = ssize_t (*)(int, struct msghdr*, int);
  static Fn fn = gesher::host::Resolve<Fn>("recvmsg");
  ssize_t n = fn(fd, &host_msg, gesher::HostMsgFlags(flags));
  if (n < 0) return gesher::FailWithLastError();
  msg->msg_flags = gesher::GuestMsgFlags(host_msg.msg_flags);
  if (msg->msg_name != nullptr) {
    gesher::FromHostAddress(host_addr, host_msg.msg_namelen,
                            static_cast<struct sockaddr*>(msg->msg_name), &msg->msg_namelen,
                            nullptr);
  }
  gesher::FromHostControl(host_control.data(), host_msg.msg_controllen, msg,
                          (flags & MSG_CMSG_CLOEXEC) != 0);
  return n;
}

ssize_t send(int fd, const void* buf, size_t len, int flags) {
  struct iovec iov{const_cast<void*>(buf), len};
  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  return sendmsg(fd, &msg, flags);
}

ssize_t sendto(int fd, const void* buf, size_t len, int flags, const struct sockaddr* addr,
               socklen_t addrlen) {
  struct iovec iov{const_cast<void*>(buf), len};
  struct msghdr msg{};
  msg.msg_name = const_cast<struct sockaddr*>(addr);
  msg.msg_namelen = addrlen;
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  return sendmsg(fd, &msg, flags);
}

ssize_t recv(int fd, void* buf, size_t len, int flags) {
  struct iovec iov{buf, len};
  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  return recvmsg(fd, &msg, flags);
}

ssize_t recvfrom(int fd, void* buf, size_t len, int flags, struct sockaddr* addr,
                 socklen_t* addrlen) {
  struct iovec iov{buf, len};
  struct msghdr msg{};
  msg.msg_name = addr;
  msg.msg_namelen = addrlen != nullptr ? *addrlen : 0;
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  ssize_t n = recvmsg(fd, &msg, flags);
  if (n >= 0 && addrlen != nullptr) *addrlen = msg.msg_namelen;
  return n;
}

int sendmmsg(int fd, struct mmsghdr* msgs, unsigned int vlen, int flags) {
  unsigned int sent = 0;
  for (unsigned int i = 0; i < vlen; ++i) {
    ssize_t n = sendmsg(fd, &msgs[i].msg_hdr, flags);
    if (n < 0) {
      if (sent > 0) return static_cast<int>(sent);
      return -1;
    }
    msgs[i].msg_len = static_cast<unsigned int>(n);
    ++sent;
  }
  return static_cast<int>(sent);
}

int recvmmsg(int fd, struct mmsghdr* msgs, unsigned int vlen, int flags, struct timespec* timeout) {
  (void)timeout;  // Darwin has no timed multi-receive; the first message blocks as usual
  unsigned int received = 0;
  for (unsigned int i = 0; i < vlen; ++i) {
    int msg_flags = flags | (i > 0 ? MSG_DONTWAIT : 0);
    ssize_t n = recvmsg(fd, &msgs[i].msg_hdr, msg_flags);
    if (n < 0) {
      if (received > 0) return static_cast<int>(received);
      return -1;
    }
    msgs[i].msg_len = static_cast<unsigned int>(n);
    ++received;
  }
  return static_cast<int>(received);
}

}  // extern "C"

namespace gesher {
namespace {

struct OptMap {
  int level;
  int name;
  int host_level;
  int host_name;
};

// Linux (level, name) -> Darwin. -1 host_name means handled specially.
const OptMap kOptMaps[] = {
    {SOL_SOCKET, SO_DEBUG, SOL_SOCKET, 0x0001},
    {SOL_SOCKET, SO_REUSEADDR, SOL_SOCKET, 0x0004},
    {SOL_SOCKET, SO_TYPE, SOL_SOCKET, 0x1008},
    {SOL_SOCKET, SO_ERROR, SOL_SOCKET, 0x1007},
    {SOL_SOCKET, SO_DONTROUTE, SOL_SOCKET, 0x0010},
    {SOL_SOCKET, SO_BROADCAST, SOL_SOCKET, 0x0020},
    {SOL_SOCKET, SO_SNDBUF, SOL_SOCKET, 0x1001},
    {SOL_SOCKET, SO_RCVBUF, SOL_SOCKET, 0x1002},
    {SOL_SOCKET, SO_KEEPALIVE, SOL_SOCKET, 0x0008},
    {SOL_SOCKET, SO_OOBINLINE, SOL_SOCKET, 0x0100},
    {SOL_SOCKET, SO_LINGER, SOL_SOCKET, 0x0080},
    {SOL_SOCKET, SO_REUSEPORT, SOL_SOCKET, 0x0200},
    {SOL_SOCKET, SO_RCVLOWAT, SOL_SOCKET, 0x1004},
    {SOL_SOCKET, SO_SNDLOWAT, SOL_SOCKET, 0x1003},
    {SOL_SOCKET, SO_RCVTIMEO, SOL_SOCKET, 0x1006},
    {SOL_SOCKET, SO_SNDTIMEO, SOL_SOCKET, 0x1005},
    {SOL_SOCKET, SO_ACCEPTCONN, SOL_SOCKET, 0x0002},
    {SOL_SOCKET, SO_TIMESTAMP, SOL_SOCKET, 0x0400},
    {SOL_SOCKET, SO_TIMESTAMPNS, SOL_SOCKET, 0x0400},  // ns precision is lost
    {SOL_SOCKET, SO_SNDBUFFORCE, SOL_SOCKET, 0x1001},
    {SOL_SOCKET, SO_RCVBUFFORCE, SOL_SOCKET, 0x1002},
    {SOL_IP, 1 /* IP_TOS */, IPPROTO_IP, 3},
    {SOL_IP, 2 /* IP_TTL */, IPPROTO_IP, 4},
    {SOL_IP, 3 /* IP_HDRINCL */, IPPROTO_IP, 2},
    {SOL_IP, 4 /* IP_OPTIONS */, IPPROTO_IP, 1},
    {SOL_IP, 32 /* IP_MULTICAST_IF */, IPPROTO_IP, 9},
    {SOL_IP, 33 /* IP_MULTICAST_TTL */, IPPROTO_IP, 10},
    {SOL_IP, 34 /* IP_MULTICAST_LOOP */, IPPROTO_IP, 11},
    {SOL_IP, 35 /* IP_ADD_MEMBERSHIP */, IPPROTO_IP, 12},
    {SOL_IP, 36 /* IP_DROP_MEMBERSHIP */, IPPROTO_IP, 13},
    {SOL_IPV6, 26 /* IPV6_V6ONLY */, IPPROTO_IPV6, 27},
    {SOL_IPV6, 17 /* IPV6_MULTICAST_IF */, IPPROTO_IPV6, 9},
    {SOL_IPV6, 18 /* IPV6_MULTICAST_HOPS */, IPPROTO_IPV6, 10},
    {SOL_IPV6, 19 /* IPV6_MULTICAST_LOOP */, IPPROTO_IPV6, 11},
    {SOL_IPV6, 20 /* IPV6_ADD_MEMBERSHIP */, IPPROTO_IPV6, 12},
    {SOL_IPV6, 21 /* IPV6_DROP_MEMBERSHIP */, IPPROTO_IPV6, 13},
    {SOL_IPV6, 16 /* IPV6_UNICAST_HOPS */, IPPROTO_IPV6, 4},
    {SOL_IPV6, 50 /* IPV6_PKTINFO */, IPPROTO_IPV6, 46},
    {SOL_IPV6, 49 /* IPV6_RECVPKTINFO */, IPPROTO_IPV6, 61},
    {SOL_IPV6, 67 /* IPV6_TCLASS */, IPPROTO_IPV6, 36},
    {SOL_TCP, 1 /* TCP_NODELAY */, IPPROTO_TCP, 1},
    {SOL_TCP, 2 /* TCP_MAXSEG */, IPPROTO_TCP, 2},
    {SOL_TCP, 3 /* TCP_CORK */, IPPROTO_TCP, 4 /* TCP_NOPUSH */},
    {SOL_TCP, 4 /* TCP_KEEPIDLE */, IPPROTO_TCP, 0x10},
    {SOL_TCP, 5 /* TCP_KEEPINTVL */, IPPROTO_TCP, 0x101},
    {SOL_TCP, 6 /* TCP_KEEPCNT */, IPPROTO_TCP, 0x102},
};

const OptMap* FindOpt(int level, int name) {
  for (const OptMap& map : kOptMaps) {
    if (map.level == level && map.name == name) return &map;
  }
  return nullptr;
}

}  // namespace

struct HostIfaddrs {
  HostIfaddrs* ifa_next;
  char* ifa_name;
  unsigned int ifa_flags;
  struct sockaddr* ifa_addr;
  struct sockaddr* ifa_netmask;
  struct sockaddr* ifa_dstaddr;
  void* ifa_data;
};

HostIfaddrs* HostGetIfAddrs() {
  using Fn = int (*)(HostIfaddrs**);
  static Fn fn = host::Resolve<Fn>("getifaddrs");
  HostIfaddrs* list = nullptr;
  if (fn(&list) < 0) return nullptr;
  return list;
}

void HostFreeIfAddrs(HostIfaddrs* list) {
  using Fn = void (*)(HostIfaddrs*);
  static Fn fn = host::Resolve<Fn>("freeifaddrs");
  fn(list);
}

socklen_t ConvertHostSockaddr(const void* host, socklen_t host_len, struct sockaddr* guest,
                              socklen_t guest_capacity) {
  socklen_t len = guest_capacity;
  FromHostAddress(static_cast<const unsigned char*>(host), host_len, guest, &len, nullptr);
  return len;
}

bool ConvertGuestSockaddr(const struct sockaddr* guest, socklen_t guest_len, void* host,
                          socklen_t* host_len) {
  HostAddress converted;
  std::string abstract_name;
  if (!ToHostAddress(guest, guest_len, &converted, false, &abstract_name)) return false;
  if (*host_len < converted.length) {
    errno = EINVAL;
    return false;
  }
  memcpy(host, converted.bytes, converted.length);
  *host_len = converted.length;
  return true;
}

int IoctlSocket(int fd, unsigned long request, void* arg) {
  if (IsNetlink(fd)) {
    errno = ENOTTY;
    return -1;
  }
  switch (request) {
    case FIONREAD: {
      using Fn = int (*)(int, unsigned long, ...);
      static Fn fn = host::Resolve<Fn>("ioctl");
      int available = 0;
      if (fn(fd, 0x4004667ful /* FIONREAD */, &available) < 0) return FailWithLastError();
      *static_cast<int*>(arg) = available;
      return 0;
    }
    case SIOCATMARK: {
      using Fn = int (*)(int, unsigned long, ...);
      static Fn fn = host::Resolve<Fn>("ioctl");
      int at_mark = 0;
      if (fn(fd, 0x40047307ul /* SIOCATMARK */, &at_mark) < 0) return FailWithLastError();
      *static_cast<int*>(arg) = at_mark;
      return 0;
    }
    case SIOCGIFCONF: {
      auto* conf = static_cast<struct ifconf*>(arg);
      HostIfaddrs* list = HostGetIfAddrs();
      if (list == nullptr) return FailWithLastError();
      size_t capacity = static_cast<size_t>(conf->ifc_len);
      size_t used = 0;
      for (HostIfaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
        if (entry->ifa_addr == nullptr) continue;
        unsigned char family = reinterpret_cast<const unsigned char*>(entry->ifa_addr)[1];
        if (family != AF_INET) continue;
        if (used + sizeof(struct ifreq) > capacity) break;
        auto* req = reinterpret_cast<struct ifreq*>(conf->ifc_buf + used);
        memset(req, 0, sizeof(*req));
        strncpy(req->ifr_name, entry->ifa_name, IFNAMSIZ - 1);
        socklen_t addr_len = sizeof(req->ifr_addr);
        FromHostAddress(reinterpret_cast<const unsigned char*>(entry->ifa_addr),
                        sizeof(struct sockaddr_in),
                        reinterpret_cast<struct sockaddr*>(&req->ifr_addr), &addr_len,
                        nullptr);
        used += sizeof(struct ifreq);
      }
      HostFreeIfAddrs(list);
      conf->ifc_len = static_cast<int>(used);
      return 0;
    }
    case SIOCGIFADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR:
    case SIOCGIFDSTADDR:
    case SIOCGIFFLAGS:
    case SIOCGIFMTU:
    case SIOCGIFHWADDR:
    case SIOCGIFINDEX: {
      auto* req = static_cast<struct ifreq*>(arg);
      HostIfaddrs* list = HostGetIfAddrs();
      if (list == nullptr) return FailWithLastError();
      int result = -1;
      for (HostIfaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
        if (strcmp(entry->ifa_name, req->ifr_name) != 0) continue;
        if (request == SIOCGIFFLAGS) {
          req->ifr_flags = static_cast<short>(entry->ifa_flags);
          result = 0;
          break;
        }
        if (request == SIOCGIFINDEX) {
          using Fn = unsigned int (*)(const char*);
          static Fn fn = host::Resolve<Fn>("if_nametoindex");
          req->ifr_ifindex = static_cast<int>(fn(entry->ifa_name));
          result = 0;
          break;
        }
        if (request == SIOCGIFMTU) {
          req->ifr_mtu = 1500;
          if (entry->ifa_addr != nullptr &&
              reinterpret_cast<const unsigned char*>(entry->ifa_addr)[1] == 18 /* AF_LINK */ &&
              entry->ifa_data != nullptr) {
            uint32_t mtu = 0;
            memcpy(&mtu, static_cast<const unsigned char*>(entry->ifa_data) + 8, sizeof(mtu));
            req->ifr_mtu = static_cast<int>(mtu);
          }
          result = 0;
          break;
        }
        if (request == SIOCGIFHWADDR) {
          if (entry->ifa_addr == nullptr ||
              reinterpret_cast<const unsigned char*>(entry->ifa_addr)[1] != 18) {
            continue;
          }
          const auto* dl = reinterpret_cast<const unsigned char*>(entry->ifa_addr);
          unsigned char nlen = dl[5];
          unsigned char alen = dl[6];
          memset(&req->ifr_hwaddr, 0, sizeof(req->ifr_hwaddr));
          req->ifr_hwaddr.sa_family = ARPHRD_ETHER;
          memcpy(req->ifr_hwaddr.sa_data, dl + 8 + nlen, alen < 6 ? alen : 6);
          result = 0;
          break;
        }
        const struct sockaddr* source = nullptr;
        if (request == SIOCGIFADDR) source = entry->ifa_addr;
        if (request == SIOCGIFNETMASK) source = entry->ifa_netmask;
        if (request == SIOCGIFBRDADDR) source = entry->ifa_dstaddr;
        if (request == SIOCGIFDSTADDR) source = entry->ifa_dstaddr;
        if (source == nullptr ||
            reinterpret_cast<const unsigned char*>(source)[1] != AF_INET) {
          continue;
        }
        socklen_t addr_len = sizeof(req->ifr_addr);
        FromHostAddress(reinterpret_cast<const unsigned char*>(source),
                        sizeof(struct sockaddr_in),
                        reinterpret_cast<struct sockaddr*>(&req->ifr_addr), &addr_len,
                        nullptr);
        result = 0;
        break;
      }
      HostFreeIfAddrs(list);
      if (result < 0) errno = ENODEV;
      return result;
    }
    default:
      errno = ENOTTY;
      return -1;
  }
}

}  // namespace gesher

extern "C" {

int setsockopt(int fd, int level, int name, const void* value, socklen_t len) {
  if (gesher::IsNetlink(fd) && level == SOL_NETLINK) {
    return gesher::NetlinkSetSockOpt(fd, level, name, value, len);
  }
  auto state = gesher::LookupSocket(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (level == SOL_SOCKET && name == SO_PASSCRED) {
    int enabled = value != nullptr && len >= sizeof(int) && *static_cast<const int*>(value) != 0;
    if (gesher::host::setsockopt()(fd, gesher::kHostSolLocal, gesher::kHostLocalCreds, &enabled,
                                    sizeof(enabled)) < 0) {
      return gesher::FailWithLastError();
    }
    return 0;
  }
  if (level == SOL_SOCKET && (name == SO_BINDTODEVICE || name == SO_BINDTOIFINDEX)) {
    uint32_t if_index = 0;
    if (name == SO_BINDTOIFINDEX) {
      if (value == nullptr || len < sizeof(int)) {
        errno = EINVAL;
        return -1;
      }
      if_index = static_cast<uint32_t>(*static_cast<const int*>(value));
    } else if (value != nullptr && len > 0) {
      char if_name[64] = {};
      memcpy(if_name, value, len < sizeof(if_name) - 1 ? len : sizeof(if_name) - 1);
      if_index = if_nametoindex(if_name);
      if (if_index == 0) {
        errno = ENODEV;
        return -1;
      }
    }
    int error = gesher_bind_socket_interface(fd, if_index);
    if (error != 0) {
      errno = error;
      return -1;
    }
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_MARK) {
    errno = ENOPROTOOPT;  // packet marking has no Darwin equivalent
    return -1;
  }
  const gesher::OptMap* map = gesher::FindOpt(level, name);
  if (map == nullptr) {
    errno = ENOPROTOOPT;
    return -1;
  }
  if (gesher::host::setsockopt()(fd, map->host_level, map->host_name, value, len) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int getsockopt(int fd, int level, int name, void* value, socklen_t* len) {
  if (gesher::IsNetlink(fd) && level == SOL_NETLINK) {
    return gesher::NetlinkGetSockOpt(fd, level, name, value, len);
  }
  auto state = gesher::LookupSocket(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (level == SOL_SOCKET && name == SO_PROTOCOL) {
    if (value == nullptr || len == nullptr || *len < sizeof(int)) {
      errno = EINVAL;
      return -1;
    }
    *static_cast<int*>(value) = state->protocol;
    *len = sizeof(int);
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_DOMAIN) {
    if (value == nullptr || len == nullptr || *len < sizeof(int)) {
      errno = EINVAL;
      return -1;
    }
    *static_cast<int*>(value) = state->domain;
    *len = sizeof(int);
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_PEERCRED) {
    // Darwin LOCAL_PEERCRED returns struct xucred; convert to ucred.
    struct Xucred {
      unsigned int cr_version;
      uid_t cr_uid;
      short cr_ngroups;
      gid_t cr_groups[16];
      void* cr_unused1;
    } xucred{};
    unsigned int xu_len = sizeof(xucred);
    if (gesher::host::getsockopt()(fd, gesher::kHostSolLocal, gesher::kHostLocalPeercred, &xucred,
                                    &xu_len) < 0) {
      return gesher::FailWithLastError();
    }
    if (value == nullptr || len == nullptr) {
      errno = EINVAL;
      return -1;
    }
    struct ucred cred{};
    cred.pid = 0;  // xucred carries no pid; LOCAL_PEERPID would, but only for stream sockets
    cred.uid = xucred.cr_uid;
    cred.gid = xucred.cr_ngroups > 0 ? xucred.cr_groups[0] : 0;
    socklen_t copy = *len < sizeof(cred) ? *len : sizeof(cred);
    memcpy(value, &cred, copy);
    *len = sizeof(cred);
    return 0;
  }
  const gesher::OptMap* map = gesher::FindOpt(level, name);
  if (map == nullptr) {
    errno = ENOPROTOOPT;
    return -1;
  }
  unsigned int host_len = len != nullptr ? *len : 0;
  if (gesher::host::getsockopt()(fd, map->host_level, map->host_name, value, &host_len) < 0) {
    return gesher::FailWithLastError();
  }
  if (len != nullptr) *len = host_len;
  if (level == SOL_SOCKET && name == SO_ERROR && value != nullptr && host_len >= sizeof(int)) {
    int* error = static_cast<int*>(value);
    *error = gesher::ErrnoFromHost(*error);
  }
  if (level == SOL_SOCKET && name == SO_TYPE && value != nullptr && host_len >= sizeof(int)) {
    *static_cast<int*>(value) = state->type;
  }
  return 0;
}

}  // extern "C"

namespace gesher {
void SocketForkLock() { g_mutex.lock(); }
void SocketForkUnlock() { g_mutex.unlock(); }
// Abstract-name sockets are files: the child takes its own reference so
// the name survives until the last holder closes.
void SocketAfterFork() {
  for (auto& [fd, state] : g_sockets) {
    if (!state->abstract_path.empty()) {
      AbstractAddRef(state->abstract_path);
    }
  }
}
}  // namespace gesher
