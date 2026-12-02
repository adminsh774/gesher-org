// gesher-base: AF_NETLINK / NETLINK_ROUTE on Darwin. The guest fd is one
// end of a datagram socketpair; the other end is the "kernel". Requests
// are answered from getifaddrs and the sysctl routing table; a PF_ROUTE
// socket feeds interface/address/route change notifications to sockets
// bound to the multicast groups. Readiness, poll and epoll work natively
// on the guest end.
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"
#include "flags_darwin.h"

#include <linux/netlink.h>
#include <linux/rtnetlink.h>

namespace gesher {
namespace {

// Darwin <net/if_dl.h> / <net/route.h> facts, spelled out so this file
// does not depend on headers the shadow include path may not carry.
struct HostSockaddrDl {
  unsigned char sdl_len;
  unsigned char sdl_family;
  unsigned short sdl_index;
  unsigned char sdl_type;
  unsigned char sdl_nlen;
  unsigned char sdl_alen;
  unsigned char sdl_slen;
  char sdl_data[46];
};

const unsigned char* DlAddr(const HostSockaddrDl* dl) {
  return reinterpret_cast<const unsigned char*>(dl->sdl_data) + dl->sdl_nlen;
}

constexpr int kHostAfLink = 18;
constexpr int kHostCtlNet = 4;

#ifndef IFLA_OPERSTATE
#define IFLA_OPERSTATE 16
#define IFLA_GROUP 27
#endif

#ifndef RTA_DST
#define RTA_DST 1
#define RTA_OIF 4
#define RTA_GATEWAY 5
#define RTA_PRIORITY 6
#define RTA_PREFSRC 7
#endif

#ifndef RTM_GETNEIGH
#define RTM_NEWNEIGH 28
#define RTM_GETNEIGH 30
#define NDA_DST 1
#define NDA_LLADDR 2
#endif

#ifndef RTNLGRP_LINK
#define RTNLGRP_LINK 1
#define RTNLGRP_IPV4_IFADDR 5
#define RTNLGRP_IPV4_ROUTE 7
#define RTNLGRP_IPV6_IFADDR 9
#define RTNLGRP_IPV6_ROUTE 11
#endif

struct GuestNdmsg {
  unsigned char ndm_family;
  unsigned char ndm_pad1;
  unsigned short ndm_pad2;
  int ndm_ifindex;
  unsigned short ndm_state;
  unsigned char ndm_flags;
  unsigned char ndm_type;
};

struct GuestRtmsg {
  unsigned char rtm_family;
  unsigned char rtm_dst_len;
  unsigned char rtm_src_len;
  unsigned char rtm_tos;
  unsigned char rtm_table;
  unsigned char rtm_protocol;
  unsigned char rtm_scope;
  unsigned char rtm_type;
  unsigned int rtm_flags;
};
constexpr int kHostPfRoute = 17;
constexpr int kHostNetRtDump = 1;
constexpr int kHostNetRtFlags = 2;

int HostSysctl(int* mib, unsigned int mib_len, void* oldp, size_t* oldlenp) {
  using Fn = int (*)(int*, unsigned int, void*, size_t*, void*, size_t);
  static Fn fn = host::Resolve<Fn>("sysctl");
  return fn(mib, mib_len, oldp, oldlenp, nullptr, 0);
}

struct NetlinkState {
  int guest_fd = -1;
  int kernel_fd = -1;
  int route_fd = -1;
  int sock_type = SOCK_RAW;
  uint32_t bound_pid = 0;
  uint32_t groups = 0;
  bool connected = false;
  std::thread route_thread;
  std::atomic<bool> stop{false};
  ~NetlinkState() {
    stop.store(true);
    if (route_fd >= 0) host::close()(route_fd);
    if (route_thread.joinable()) route_thread.join();
    if (kernel_fd >= 0) host::close()(kernel_fd);
  }
};

std::mutex g_mutex;
std::map<int, std::shared_ptr<NetlinkState>> g_netlinks;

std::shared_ptr<NetlinkState> LookupNetlink(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_netlinks.find(fd);
  return it == g_netlinks.end() ? nullptr : it->second;
}

// ------------------------------------------------------------ message build

struct MessageBuilder {
  std::vector<unsigned char> bytes;

  void Begin(uint16_t type, uint16_t flags, uint32_t seq) {
    size_t at = bytes.size();
    bytes.resize(at + NLMSG_HDRLEN, 0);
    auto* header = reinterpret_cast<struct nlmsghdr*>(bytes.data() + at);
    header->nlmsg_len = NLMSG_HDRLEN;
    header->nlmsg_type = type;
    header->nlmsg_flags = flags;
    header->nlmsg_seq = seq;
    header->nlmsg_pid = 0;
  }

  template <typename T>
  void Append(const T& value) {
    size_t at = bytes.size();
    bytes.resize(at + sizeof(T), 0);
    memcpy(bytes.data() + at, &value, sizeof(T));
  }

  void AppendBytes(const void* data, size_t length) {
    size_t at = bytes.size();
    bytes.resize(at + length, 0);
    memcpy(bytes.data() + at, data, length);
  }

  void Attr(uint16_t type, const void* data, size_t length) {
    struct rtattr attr{};
    attr.rta_len = static_cast<unsigned short>(RTA_LENGTH(length));
    attr.rta_type = type;
    Append(attr);
    AppendBytes(data, length);
    size_t padding = RTA_ALIGN(attr.rta_len) - attr.rta_len;
    bytes.resize(bytes.size() + padding, 0);
  }

  void AttrU32(uint16_t type, uint32_t value) { Attr(type, &value, sizeof(value)); }
  void AttrU8(uint16_t type, uint8_t value) { Attr(type, &value, sizeof(value)); }
  void AttrString(uint16_t type, const char* value) { Attr(type, value, strlen(value) + 1); }

  // Sets nlmsg_len for the message begun at `at` and aligns the buffer.
  void Seal(size_t at) {
    auto* header = reinterpret_cast<struct nlmsghdr*>(bytes.data() + at);
    header->nlmsg_len = static_cast<uint32_t>(bytes.size() - at);
    bytes.resize(at + NLMSG_ALIGN(header->nlmsg_len), 0);
  }

  size_t Mark() const { return bytes.size(); }
};

void SendToGuest(const std::shared_ptr<NetlinkState>& state, const std::vector<unsigned char>& data) {
  if (data.empty()) return;
  using Fn = ssize_t (*)(int, const void*, size_t, int);
  static Fn fn = host::Resolve<Fn>("send");
  fn(state->kernel_fd, data.data(), data.size(), 0);
}

void SendError(const std::shared_ptr<NetlinkState>& state, const struct nlmsghdr* request, int error) {
  MessageBuilder builder;
  size_t at = builder.Mark();
  builder.Begin(NLMSG_ERROR, 0, request->nlmsg_seq);
  struct nlmsgerr payload{};
  payload.error = -error;
  payload.msg = *request;
  builder.Append(payload);
  builder.Seal(at);
  SendToGuest(state, builder.bytes);
}

void SendDone(const std::shared_ptr<NetlinkState>& state, uint32_t seq) {
  MessageBuilder builder;
  size_t at = builder.Mark();
  builder.Begin(NLMSG_DONE, NLM_F_MULTI, seq);
  int zero = 0;
  builder.Append(zero);
  builder.Seal(at);
  SendToGuest(state, builder.bytes);
}

// ------------------------------------------------------------ interface data

struct InterfaceInfo {
  std::string name;
  unsigned int index = 0;
  unsigned int flags = 0;
  unsigned char mac[6] = {};
  bool has_mac = false;
  unsigned int mtu = 1500;
};

unsigned int GuestIfFlags(unsigned int host_flags) {
  unsigned int flags = host_flags & (IFF_UP | IFF_BROADCAST | IFF_LOOPBACK | IFF_RUNNING |
                                     IFF_POINTOPOINT | IFF_NOARP | IFF_PROMISC | IFF_ALLMULTI);
  if (host_flags & 0x8000) flags |= IFF_MULTICAST;  // Darwin IFF_MULTICAST
  return flags;
}

unsigned short ArpType(const InterfaceInfo& info) {
  if (info.flags & IFF_LOOPBACK) return 772;  // ARPHRD_LOOPBACK
  if (info.name.rfind("utun", 0) == 0 || info.name.rfind("tun", 0) == 0) return 0xFFFE;  // ARPHRD_NONE
  return 1;  // ARPHRD_ETHER
}

std::vector<InterfaceInfo> Interfaces() {
  std::vector<InterfaceInfo> result;
  struct ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return result;
  for (struct ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
    if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != kHostAfLink) continue;
    InterfaceInfo info;
    info.name = entry->ifa_name;
    info.index = if_nametoindex(entry->ifa_name);
    info.flags = entry->ifa_flags;
    const auto* dl = reinterpret_cast<const HostSockaddrDl*>(entry->ifa_addr);
    if (dl->sdl_alen == 6) {
      memcpy(info.mac, DlAddr(dl), 6);
      info.has_mac = true;
    }
    int probe = host::socket()(AF_INET, SOCK_DGRAM, 0);
    if (probe >= 0) {
      struct ifreq request{};
      strncpy(request.ifr_name, info.name.c_str(), sizeof(request.ifr_name) - 1);
      if (ioctl(probe, 0xc0206933 /* SIOCGIFMTU */, &request) == 0) {
        info.mtu = static_cast<unsigned int>(request.ifr_mtu);
      }
      host::close()(probe);
    }
    result.push_back(info);
  }
  freeifaddrs(list);
  return result;
}

void AppendLinkMessage(MessageBuilder* builder, uint16_t type, uint32_t seq, uint16_t flags,
                       const InterfaceInfo& info) {
  size_t at = builder->Mark();
  builder->Begin(type, flags, seq);
  struct ifinfomsg message{};
  message.ifi_family = AF_UNSPEC;
  message.ifi_type = ArpType(info);
  message.ifi_index = static_cast<int>(info.index);
  message.ifi_flags = GuestIfFlags(info.flags);
  message.ifi_change = 0xFFFFFFFF;
  builder->Append(message);
  builder->AttrString(IFLA_IFNAME, info.name.c_str());
  builder->AttrU32(IFLA_MTU, info.mtu);
  if (info.has_mac) builder->Attr(IFLA_ADDRESS, info.mac, 6);
  builder->AttrU8(IFLA_OPERSTATE, (info.flags & IFF_RUNNING) ? 6 : 2);
  builder->AttrU32(IFLA_GROUP, 0);
  builder->Seal(at);
}

int PrefixLength(const struct sockaddr* mask, int family) {
  if (mask == nullptr) return family == AF_INET ? 32 : 128;
  const unsigned char* bytes = reinterpret_cast<const unsigned char*>(mask);
  size_t offset = family == AF_INET ? offsetof(struct sockaddr_in, sin_addr)
                                    : offsetof(struct sockaddr_in6, sin6_addr);
  size_t length = family == AF_INET ? 4 : 16;
  int bits = 0;
  for (size_t i = 0; i < length; ++i) {
    unsigned char byte = bytes[offset + i];
    while (byte) {
      bits += byte & 1;
      byte >>= 1;
    }
  }
  return bits;
}

void AppendAddrMessage(MessageBuilder* builder, uint16_t type, uint32_t seq, uint16_t flags,
                       const struct ifaddrs* entry) {
  int family = entry->ifa_addr->sa_family;
  size_t at = builder->Mark();
  builder->Begin(type, flags, seq);
  struct ifaddrmsg message{};
  message.ifa_family = static_cast<unsigned char>(family == AF_INET6 ? AF_INET6 : AF_INET);
  message.ifa_prefixlen = static_cast<unsigned char>(PrefixLength(entry->ifa_netmask, family));
  message.ifa_flags = 0;
  message.ifa_scope = (entry->ifa_flags & IFF_LOOPBACK) ? 254 : 0;
  message.ifa_index = if_nametoindex(entry->ifa_name);
  builder->Append(message);
  size_t addr_len = family == AF_INET ? 4 : 16;
  size_t addr_offset = family == AF_INET ? offsetof(struct sockaddr_in, sin_addr)
                                         : offsetof(struct sockaddr_in6, sin6_addr);
  const unsigned char* addr_bytes = reinterpret_cast<const unsigned char*>(entry->ifa_addr);
  builder->Attr(IFA_ADDRESS, addr_bytes + addr_offset, addr_len);
  builder->Attr(IFA_LOCAL, addr_bytes + addr_offset, addr_len);
  builder->AttrString(IFA_LABEL, entry->ifa_name);
  if (entry->ifa_broadaddr != nullptr && (entry->ifa_flags & IFF_BROADCAST)) {
    const unsigned char* bcast = reinterpret_cast<const unsigned char*>(entry->ifa_broadaddr);
    builder->Attr(IFA_BROADCAST, bcast + addr_offset, addr_len);
  }
  builder->Seal(at);
}

// ------------------------------------------------------------ routes

struct HostRtMsghdr {
  unsigned short rtm_msglen;
  unsigned char rtm_version;
  unsigned char rtm_type;
  unsigned short rtm_index;
  int rtm_flags;
  int rtm_addrs;
  int rtm_pid;
  int rtm_seq;
  int rtm_errno;
  int rtm_use;
  unsigned int rtm_inits;
  unsigned int rtm_rmx[14];
};

const unsigned char* RtSockaddr(const HostRtMsghdr* header, int wanted_bit) {
  const unsigned char* at = reinterpret_cast<const unsigned char*>(header) + sizeof(HostRtMsghdr);
  const unsigned char* end = reinterpret_cast<const unsigned char*>(header) + header->rtm_msglen;
  for (int bit = 1; bit <= 0x80; bit <<= 1) {
    if (!(header->rtm_addrs & bit)) continue;
    if (at >= end) return nullptr;
    if (bit == wanted_bit) return at;
    size_t length = at[0];
    at += length < 4 ? 4 : (length + 3) & ~size_t{3};
  }
  return nullptr;
}

void AppendRouteMessage(MessageBuilder* builder, uint16_t type, uint32_t seq, uint16_t flags,
                        const HostRtMsghdr* route) {
  const unsigned char* dst = RtSockaddr(route, 0x1 /* RTA_DST */);
  if (dst == nullptr) return;
  int host_family = dst[1];
  if (host_family != AF_INET && host_family != 30) return;
  int family = host_family == 30 ? AF_INET6 : AF_INET;
  const unsigned char* gateway = RtSockaddr(route, 0x2 /* RTA_GATEWAY */);
  const unsigned char* netmask = RtSockaddr(route, 0x4 /* RTA_NETMASK */);
  const unsigned char* ifa = RtSockaddr(route, 0x20 /* RTA_IFA */);
  size_t addr_len = family == AF_INET ? 4 : 16;
  size_t addr_offset = family == AF_INET ? offsetof(struct sockaddr_in, sin_addr)
                                         : offsetof(struct sockaddr_in6, sin6_addr);

  size_t at = builder->Mark();
  builder->Begin(type, flags, seq);
  GuestRtmsg message{};
  message.rtm_family = static_cast<unsigned char>(family);
  message.rtm_dst_len = static_cast<unsigned char>(
      netmask != nullptr ? PrefixLength(reinterpret_cast<const struct sockaddr*>(netmask), family)
                         : (family == AF_INET ? 32 : 128));
  message.rtm_src_len = 0;
  message.rtm_tos = 0;
  message.rtm_table = 254;  // RT_TABLE_MAIN
  message.rtm_protocol = (route->rtm_flags & 0x800) ? 4 : 2;  // STATIC : KERNEL
  message.rtm_scope = gateway != nullptr ? 0 : 253;           // UNIVERSE : LINK
  message.rtm_type = 1;                                       // RTN_UNICAST
  message.rtm_flags = 0;
  builder->Append(message);
  builder->Attr(RTA_DST, dst + addr_offset, addr_len);
  if (gateway != nullptr && gateway[1] == host_family) {
    builder->Attr(RTA_GATEWAY, gateway + addr_offset, addr_len);
  }
  builder->AttrU32(RTA_OIF, route->rtm_index);
  if (ifa != nullptr && ifa[1] == host_family) {
    builder->Attr(RTA_PREFSRC, ifa + addr_offset, addr_len);
  }
  builder->AttrU32(RTA_PRIORITY, 0);
  builder->Seal(at);
}

std::vector<unsigned char> RouteDump() {
  std::vector<unsigned char> dump;
  int mib[6] = {kHostCtlNet, kHostPfRoute, 0, 0, kHostNetRtDump, 0};
  size_t length = 0;
  if (HostSysctl(mib, 6, nullptr, &length) != 0) return dump;
  dump.resize(length);
  if (HostSysctl(mib, 6, dump.data(), &length) != 0) return {};
  dump.resize(length);
  return dump;
}

// ------------------------------------------------------------ request handling

void HandleDump(const std::shared_ptr<NetlinkState>& state, const struct nlmsghdr* request) {
  uint32_t seq = request->nlmsg_seq;
  MessageBuilder builder;
  if (request->nlmsg_type == RTM_GETLINK) {
    int wanted_index = 0;
    if (request->nlmsg_len >= NLMSG_LENGTH(sizeof(struct ifinfomsg))) {
      const auto* query = reinterpret_cast<const struct ifinfomsg*>(NLMSG_DATA(request));
      wanted_index = query->ifi_index;
    }
    bool found = false;
    for (const InterfaceInfo& info : Interfaces()) {
      if (wanted_index != 0 && static_cast<int>(info.index) != wanted_index) continue;
      AppendLinkMessage(&builder, RTM_NEWLINK, seq, NLM_F_MULTI, info);
      found = true;
    }
    if (wanted_index != 0 && !found) {
      SendError(state, request, ENODEV);
      return;
    }
  } else if (request->nlmsg_type == RTM_GETADDR) {
    int wanted_family = AF_UNSPEC;
    if (request->nlmsg_len >= NLMSG_LENGTH(sizeof(struct ifaddrmsg))) {
      const auto* query = reinterpret_cast<const struct ifaddrmsg*>(NLMSG_DATA(request));
      wanted_family = query->ifa_family;
    }
    struct ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
      for (struct ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
        if (entry->ifa_addr == nullptr) continue;
        int family = entry->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) continue;
        if (wanted_family != AF_UNSPEC && family != wanted_family) continue;
        AppendAddrMessage(&builder, RTM_NEWADDR, seq, NLM_F_MULTI, entry);
      }
      freeifaddrs(list);
    }
  } else if (request->nlmsg_type == RTM_GETROUTE) {
    int wanted_family = AF_UNSPEC;
    if (request->nlmsg_len >= NLMSG_LENGTH(sizeof(GuestRtmsg))) {
      const auto* query = reinterpret_cast<const GuestRtmsg*>(NLMSG_DATA(request));
      wanted_family = query->rtm_family;
    }
    std::vector<unsigned char> dump = RouteDump();
    size_t at = 0;
    while (at + sizeof(HostRtMsghdr) <= dump.size()) {
      const auto* route = reinterpret_cast<const HostRtMsghdr*>(dump.data() + at);
      if (route->rtm_msglen == 0) break;
      const unsigned char* dst = RtSockaddr(route, 0x1);
      if (dst != nullptr) {
        int family = dst[1] == 30 ? AF_INET6 : AF_INET;
        if (wanted_family == AF_UNSPEC || family == wanted_family) {
          AppendRouteMessage(&builder, RTM_NEWROUTE, seq, NLM_F_MULTI, route);
        }
      }
      at += route->rtm_msglen;
    }
  } else if (request->nlmsg_type == RTM_GETNEIGH) {
    int mib[6] = {kHostCtlNet, kHostPfRoute, 0, AF_INET, kHostNetRtFlags, 0x400 /* RTF_LLINFO */};
    size_t length = 0;
    if (HostSysctl(mib, 6, nullptr, &length) == 0) {
      std::vector<unsigned char> dump(length);
      if (HostSysctl(mib, 6, dump.data(), &length) == 0) {
        size_t at = 0;
        while (at + sizeof(HostRtMsghdr) <= length) {
          const auto* route = reinterpret_cast<const HostRtMsghdr*>(dump.data() + at);
          if (route->rtm_msglen == 0) break;
          const unsigned char* dst = RtSockaddr(route, 0x1);
          const unsigned char* gateway = RtSockaddr(route, 0x2);
          if (dst != nullptr && dst[1] == AF_INET) {
            size_t mark = builder.Mark();
            builder.Begin(RTM_NEWNEIGH, NLM_F_MULTI, seq);
            GuestNdmsg message{};
            message.ndm_family = AF_INET;
            message.ndm_ifindex = route->rtm_index;
            message.ndm_state = 4;  // NUD_STALE
            message.ndm_type = 1;   // RTN_UNICAST
            builder.Append(message);
            builder.Attr(NDA_DST, dst + offsetof(struct sockaddr_in, sin_addr), 4);
            if (gateway != nullptr && gateway[1] == kHostAfLink) {
              const auto* dl = reinterpret_cast<const HostSockaddrDl*>(gateway);
              if (dl->sdl_alen == 6) builder.Attr(NDA_LLADDR, DlAddr(dl), 6);
            }
            builder.Seal(mark);
          }
          at += route->rtm_msglen;
        }
      }
    }
  } else {
    SendError(state, request, EOPNOTSUPP);
    return;
  }
  SendToGuest(state, builder.bytes);
  SendDone(state, seq);
  if (request->nlmsg_flags & NLM_F_ACK) SendError(state, request, 0);
}

void HandleRequest(const std::shared_ptr<NetlinkState>& state, const unsigned char* data,
                   size_t length) {
  size_t at = 0;
  while (at + sizeof(struct nlmsghdr) <= length) {
    const auto* request = reinterpret_cast<const struct nlmsghdr*>(data + at);
    if (request->nlmsg_len < sizeof(struct nlmsghdr) || at + request->nlmsg_len > length) break;
    switch (request->nlmsg_type) {
      case RTM_GETLINK:
      case RTM_GETADDR:
      case RTM_GETROUTE:
      case RTM_GETNEIGH:
        HandleDump(state, request);
        break;
      case NLMSG_DONE:
        break;
      default:
        SendError(state, request, EOPNOTSUPP);
        break;
    }
    at += NLMSG_ALIGN(request->nlmsg_len);
  }
}

// ------------------------------------------------------------ route events

void NotifyDump(const std::shared_ptr<NetlinkState>& state, uint16_t type) {
  MessageBuilder builder;
  if (type == RTM_NEWLINK || type == RTM_DELLINK) {
    for (const InterfaceInfo& info : Interfaces()) {
      AppendLinkMessage(&builder, type, 0, 0, info);
    }
  } else if (type == RTM_NEWADDR || type == RTM_DELADDR) {
    struct ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
      for (struct ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
        if (entry->ifa_addr == nullptr) continue;
        int family = entry->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) continue;
        AppendAddrMessage(&builder, type, 0, 0, entry);
      }
      freeifaddrs(list);
    }
  } else if (type == RTM_NEWROUTE || type == RTM_DELROUTE) {
    std::vector<unsigned char> dump = RouteDump();
    size_t at = 0;
    while (at + sizeof(HostRtMsghdr) <= dump.size()) {
      const auto* route = reinterpret_cast<const HostRtMsghdr*>(dump.data() + at);
      if (route->rtm_msglen == 0) break;
      AppendRouteMessage(&builder, type, 0, 0, route);
      at += route->rtm_msglen;
    }
  }
  SendToGuest(state, builder.bytes);
}

void RouteThread(std::shared_ptr<NetlinkState> state) {
  unsigned char buffer[4096];
  while (!state->stop.load()) {
    struct pollfd pfd{state->route_fd, POLLIN, 0};
    if (poll(&pfd, 1, 500) <= 0) continue;
    ssize_t n = host::read()(state->route_fd, buffer, sizeof(buffer));
    if (n < static_cast<ssize_t>(sizeof(HostRtMsghdr))) continue;
    const auto* message = reinterpret_cast<const HostRtMsghdr*>(buffer);
    uint32_t groups = state->groups;
    switch (message->rtm_type) {
      case 0xe:  // RTM_IFINFO
        if (groups & (1u << (RTNLGRP_LINK - 1))) NotifyDump(state, RTM_NEWLINK);
        break;
      case 0xc:  // RTM_NEWADDR
        if (groups & (1u << (RTNLGRP_IPV4_IFADDR - 1)) ||
            groups & (1u << (RTNLGRP_IPV6_IFADDR - 1))) {
          NotifyDump(state, RTM_NEWADDR);
        }
        break;
      case 0xd:  // RTM_DELADDR
        if (groups & (1u << (RTNLGRP_IPV4_IFADDR - 1)) ||
            groups & (1u << (RTNLGRP_IPV6_IFADDR - 1))) {
          NotifyDump(state, RTM_DELADDR);
        }
        break;
      case 0x1:  // RTM_ADD
      case 0x3:  // RTM_CHANGE
        if (groups & (1u << (RTNLGRP_IPV4_ROUTE - 1)) ||
            groups & (1u << (RTNLGRP_IPV6_ROUTE - 1))) {
          NotifyDump(state, RTM_NEWROUTE);
        }
        break;
      case 0x2:  // RTM_DELETE
        if (groups & (1u << (RTNLGRP_IPV4_ROUTE - 1)) ||
            groups & (1u << (RTNLGRP_IPV6_ROUTE - 1))) {
          NotifyDump(state, RTM_DELROUTE);
        }
        break;
      default:
        break;
    }
  }
}

void StartRouteThread(const std::shared_ptr<NetlinkState>& state) {
  if (state->route_fd >= 0) return;
  int fd = host::socket()(kHostPfRoute, SOCK_RAW, 0);
  if (fd < 0) return;
  state->route_fd = fd;
  state->route_thread = std::thread(RouteThread, state);
}

}  // namespace

bool IsNetlink(int fd) { return LookupNetlink(fd) != nullptr; }

int CreateNetlinkSocket(int sock_type, bool nonblocking) {
  int pair[2];
  using Fn = int (*)(int, int, int, int*);
  static Fn fn = host::Resolve<Fn>("socketpair");
  if (fn(AF_UNIX, SOCK_DGRAM, 0, pair) < 0) return FailWithLastError();
  auto state = std::make_shared<NetlinkState>();
  state->guest_fd = pair[0];
  state->kernel_fd = pair[1];
  state->sock_type = sock_type;
  state->bound_pid = static_cast<uint32_t>(getpid());
  host::fcntl()(pair[1], F_SETFL, darwin_flags::kHostNonblock);
  RegisterOfd(pair[0], O_RDWR | (nonblocking ? O_NONBLOCK : 0));
  if (nonblocking) host::fcntl()(pair[0], F_SETFL, darwin_flags::kHostNonblock);
  RegisterSocket(pair[0], AF_NETLINK, sock_type, NETLINK_ROUTE);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_netlinks[pair[0]] = state;
  return pair[0];
}

void ForgetNetlink(int fd) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_netlinks.erase(fd);
}

void CopyNetlinkRegistration(int from, int to) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_netlinks.find(from);
  if (it != g_netlinks.end()) g_netlinks[to] = it->second;
}

int NetlinkBind(int fd, const struct sockaddr* addr, socklen_t len) {
  auto state = LookupNetlink(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (addr == nullptr || len < sizeof(struct sockaddr_nl)) {
    errno = EINVAL;
    return -1;
  }
  const auto* nl = reinterpret_cast<const struct sockaddr_nl*>(addr);
  if (nl->nl_family != AF_NETLINK) {
    errno = EINVAL;
    return -1;
  }
  state->bound_pid = nl->nl_pid != 0 ? nl->nl_pid : static_cast<uint32_t>(getpid());
  state->groups = nl->nl_groups;
  if (state->groups != 0) StartRouteThread(state);
  return 0;
}

int NetlinkConnect(int fd, const struct sockaddr* addr, socklen_t len) {
  auto state = LookupNetlink(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (addr != nullptr && len >= sizeof(sa_family_t) && addr->sa_family == AF_UNSPEC) {
    state->connected = false;
    return 0;
  }
  if (addr == nullptr || len < sizeof(struct sockaddr_nl)) {
    errno = EINVAL;
    return -1;
  }
  const auto* nl = reinterpret_cast<const struct sockaddr_nl*>(addr);
  if (nl->nl_family != AF_NETLINK) {
    errno = EINVAL;
    return -1;
  }
  state->connected = true;
  return 0;
}

int NetlinkGetName(int fd, struct sockaddr* addr, socklen_t* len, bool peer) {
  auto state = LookupNetlink(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (addr == nullptr || len == nullptr) {
    errno = EINVAL;
    return -1;
  }
  struct sockaddr_nl nl{};
  nl.nl_family = AF_NETLINK;
  nl.nl_pid = peer ? 0 : state->bound_pid;
  nl.nl_groups = peer ? 0 : state->groups;
  socklen_t copy = *len < sizeof(nl) ? *len : sizeof(nl);
  memcpy(addr, &nl, copy);
  *len = sizeof(nl);
  return 0;
}

ssize_t NetlinkSend(int fd, const struct msghdr* msg, int flags) {
  auto state = LookupNetlink(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  std::vector<unsigned char> data;
  size_t total = 0;
  for (size_t i = 0; i < msg->msg_iovlen; ++i) total += msg->msg_iov[i].iov_len;
  data.resize(total);
  size_t at = 0;
  for (size_t i = 0; i < msg->msg_iovlen; ++i) {
    memcpy(data.data() + at, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
    at += msg->msg_iov[i].iov_len;
  }
  HandleRequest(state, data.data(), data.size());
  (void)flags;
  return static_cast<ssize_t>(total);
}

int NetlinkSetSockOpt(int fd, int level, int name, const void* value, socklen_t len) {
  auto state = LookupNetlink(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (level == SOL_NETLINK) {
    if (name == NETLINK_ADD_MEMBERSHIP || name == NETLINK_DROP_MEMBERSHIP) {
      if (value == nullptr || len < sizeof(int)) {
        errno = EINVAL;
        return -1;
      }
      int group = *static_cast<const int*>(value);
      if (group <= 0 || group > 31) {
        errno = EINVAL;
        return -1;
      }
      if (name == NETLINK_ADD_MEMBERSHIP) {
        state->groups |= (1u << (group - 1));
        StartRouteThread(state);
      } else {
        state->groups &= ~(1u << (group - 1));
      }
      return 0;
    }
    // PKTINFO, BROADCAST_ERROR, NO_ENOBUFS, CAP_ACK, EXT_ACK: accepted;
    // this backend generates no pktinfo or extended ack data.
    return 0;
  }
  errno = ENOPROTOOPT;
  return -1;
}

int NetlinkGetSockOpt(int fd, int level, int name, void* value, socklen_t* len) {
  auto state = LookupNetlink(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (level == SOL_NETLINK && name == 12 /* NETLINK_GET_STRICT_CHK */) {
    if (value == nullptr || len == nullptr || *len < sizeof(int)) {
      errno = EINVAL;
      return -1;
    }
    *static_cast<int*>(value) = 0;
    *len = sizeof(int);
    return 0;
  }
  if (level == SOL_NETLINK) {
    if (value == nullptr || len == nullptr || *len < sizeof(int)) {
      errno = EINVAL;
      return -1;
    }
    *static_cast<int*>(value) = 0;
    *len = sizeof(int);
    return 0;
  }
  errno = ENOPROTOOPT;
  return -1;
}

}  // namespace gesher

namespace gesher {
void NetlinkForkLock() { g_mutex.lock(); }
void NetlinkForkUnlock() { g_mutex.unlock(); }
// The route-forwarding threads do not exist in the child: restart them
// for instances with bound groups. The route socket itself is inherited
// but its thread is gone, so reopen it.
void NetlinkAfterFork() {
  for (auto& [fd, state] : g_netlinks) {
    if (state->route_thread.joinable()) state->route_thread.detach();
    if (state->route_fd >= 0) {
      host::close()(state->route_fd);
      state->route_fd = -1;
    }
    state->stop.store(false);
    if (state->groups != 0) StartRouteThread(state);
  }
}
}  // namespace gesher
