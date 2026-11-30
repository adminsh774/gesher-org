// Public numeric-only DNS adapter contracts shared with native ELF fixtures.
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <stdint.h>
#include <string.h>

struct addrinfo_contract_row {
  int32_t flags, family, socktype, protocol;
  uint32_t address_length;
  char* canonical_name;
  struct sockaddr* address;
  struct addrinfo_contract_row* next;
};
typedef int (*addrinfo_contract_get_fn)(const char*, const char*, const struct addrinfo_contract_row*, struct addrinfo_contract_row**);
typedef int (*addrinfo_contract_network_fn)(uint64_t, const char*, const char*, const struct addrinfo_contract_row*, struct addrinfo_contract_row**);
typedef void (*addrinfo_contract_free_fn)(struct addrinfo_contract_row*);
static int addrinfo_contract_numeric_list(const struct addrinfo_contract_row* row) {
  int count = 0;
  for (; row != NULL; row = row->next) {
    if (++count > 8 || row->family != AF_INET || row->socktype != SOCK_STREAM ||
        row->protocol != IPPROTO_TCP || row->address == NULL || row->address_length != sizeof(struct sockaddr_in)) return 0;
    const struct sockaddr_in* address = (const struct sockaddr_in*)row->address;
    if (address->sin_family != AF_INET || ntohs(address->sin_port) != 80 ||
        ntohl(address->sin_addr.s_addr) != UINT32_C(0x7f000001)) return 0;
  }
  return count > 0;
}
static void test_addrinfo_contracts(void) {
  addrinfo_contract_get_fn get = (addrinfo_contract_get_fn)dlsym(RTLD_DEFAULT, "getaddrinfo");
  addrinfo_contract_network_fn network = (addrinfo_contract_network_fn)dlsym(RTLD_DEFAULT, "android_getaddrinfofornetwork");
  addrinfo_contract_free_fn release = (addrinfo_contract_free_fn)dlsym(RTLD_DEFAULT, "freeaddrinfo");
  check("getaddrinfo: public exports", get && network && release);
  if (!get || !network || !release) return;
  struct addrinfo_contract_row hints;
  memset(&hints, 0, sizeof(hints));
  hints.flags = 0x4 | 0x8;  // bionic AI_NUMERICHOST | AI_NUMERICSERV
  hints.family = AF_INET;
  hints.socktype = SOCK_STREAM;
  hints.protocol = IPPROTO_TCP;
  struct addrinfo_contract_row* result = NULL;
  int rc = get("127.0.0.1", "80", &hints, &result);
  check("getaddrinfo: numeric loopback retains address and protocol", rc == 0 && addrinfo_contract_numeric_list(result));
  release(result);
  result = NULL;
  rc = network(0, "127.0.0.1", "80", &hints, &result);
  check("getaddrinfo: default-network wrapper retains numeric results", rc == 0 && addrinfo_contract_numeric_list(result));
  release(result);
  release(NULL);
  // Android rejects AI_ALL and the two historical V4MAPPED constants too.
  const int32_t invalid_flags[] = {0x10, 0x20, 0x100, 0x200, 0x800, 0x1000, 0x40000000, -1};
  for (unsigned i = 0; i < sizeof(invalid_flags) / sizeof(invalid_flags[0]); ++i) {
    hints.flags = 0x4 | 0x8 | invalid_flags[i];
    result = (struct addrinfo_contract_row*)(uintptr_t)1;
    rc = get("127.0.0.1", "80", &hints, &result);
    check("getaddrinfo: unknown guest flags report EAI_BADFLAGS and null output", rc == 3 && result == NULL);
    if (result != (struct addrinfo_contract_row*)(uintptr_t)1) release(result);
    result = (struct addrinfo_contract_row*)(uintptr_t)1;
    rc = network(0, "127.0.0.1", "80", &hints, &result);
    check("getaddrinfo: network wrapper rejects unknown guest flags", rc == 3 && result == NULL);
    if (result != (struct addrinfo_contract_row*)(uintptr_t)1) release(result);
  }
  hints.flags = 0x100;
  result = (struct addrinfo_contract_row*)(uintptr_t)1;
  check("getaddrinfo: missing query precedes invalid flags",
        get(NULL, NULL, &hints, &result) == 8 && result == NULL);
  if (result != (struct addrinfo_contract_row*)(uintptr_t)1) release(result);
  result = (struct addrinfo_contract_row*)(uintptr_t)1;
  check("getaddrinfo: network missing query precedes invalid flags",
        network(0, NULL, NULL, &hints, &result) == 8 && result == NULL);
  if (result != (struct addrinfo_contract_row*)(uintptr_t)1) release(result);
  for (unsigned field = 0; field < 4; ++field) {
    struct addrinfo_contract_row invalid = hints;
    if (field == 0) invalid.address_length = 1;
    if (field == 1) invalid.canonical_name = (char*)(uintptr_t)1;
    if (field == 2) invalid.address = (struct sockaddr*)(uintptr_t)1;
    if (field == 3) invalid.next = (struct addrinfo_contract_row*)(uintptr_t)1;
    result = (struct addrinfo_contract_row*)(uintptr_t)1;
    check("getaddrinfo: invalid hints metadata precedes invalid flags",
          get("127.0.0.1", "80", &invalid, &result) == 12 && result == NULL);
    if (result != (struct addrinfo_contract_row*)(uintptr_t)1) release(result);
    result = (struct addrinfo_contract_row*)(uintptr_t)1;
    check("getaddrinfo: network invalid hints metadata reports EAI_BADHINTS",
          network(0, "127.0.0.1", "80", &invalid, &result) == 12 && result == NULL);
    if (result != (struct addrinfo_contract_row*)(uintptr_t)1) release(result);
  }
  hints.flags = 0x4 | 0x8;
  check("getaddrinfo: null result pointer is a reported error", get("127.0.0.1", "80", &hints, NULL) == 4);
  result = NULL;
  errno = 0;
  rc = network(1, "127.0.0.1", "80", &hints, &result);
  check("getaddrinfo: invalid network handle remains EAI_SYSTEM/EINVAL", rc == 11 && errno == EINVAL);

  // bionic's netId entry points (resolv_netid.h): NETID_UNSET is the
  // process's network, with or without NETID_USE_LOCAL_NAMESERVERS.
  typedef int (*addrinfo_contract_fornet_fn)(const char*, const char*, const struct addrinfo_contract_row*,
                                             unsigned, unsigned, struct addrinfo_contract_row**);
  typedef struct hostent* (*addrinfo_contract_byname2_fn)(const char*, int);
  typedef struct hostent* (*addrinfo_contract_bynamefornet_fn)(const char*, int, unsigned, unsigned);
  typedef struct hostent* (*addrinfo_contract_byaddrfornet_fn)(const void*, unsigned, int, unsigned, unsigned);
  addrinfo_contract_fornet_fn fornet =
      (addrinfo_contract_fornet_fn)dlsym(RTLD_DEFAULT, "android_getaddrinfofornet");
  addrinfo_contract_byname2_fn byname2 = (addrinfo_contract_byname2_fn)dlsym(RTLD_DEFAULT, "gethostbyname2");
  addrinfo_contract_bynamefornet_fn bynamefornet =
      (addrinfo_contract_bynamefornet_fn)dlsym(RTLD_DEFAULT, "android_gethostbynamefornet");
  addrinfo_contract_byaddrfornet_fn byaddrfornet =
      (addrinfo_contract_byaddrfornet_fn)dlsym(RTLD_DEFAULT, "android_gethostbyaddrfornet");
  check("gethostbyname2 and the netId resolver entry points are exported",
        fornet && byname2 && bynamefornet && byaddrfornet);
  if (!fornet || !byname2 || !bynamefornet || !byaddrfornet) return;
  result = NULL;
  rc = fornet("127.0.0.1", "80", &hints, 0, 0, &result);
  check("android_getaddrinfofornet: NETID_UNSET resolves as getaddrinfo",
        rc == 0 && addrinfo_contract_numeric_list(result));
  release(result);
  result = NULL;
  rc = fornet("127.0.0.1", "80", &hints, 0x80000000u, 0, &result);
  check("android_getaddrinfofornet: NETID_USE_LOCAL_NAMESERVERS alone is NETID_UNSET",
        rc == 0 && addrinfo_contract_numeric_list(result));
  release(result);
  // Gesher does not pick another network for a name when the netId is
  // unknown (EINVAL); a numeric address needs no network, as in bionic.
  result = (struct addrinfo_contract_row*)(uintptr_t)1;
  errno = 0;
  rc = fornet("localhost", "80", &hints, 50, 0, &result);
  check("android_getaddrinfofornet: an unknown netId is EAI_SYSTEM/EINVAL for a name",
        rc == 11 && errno == EINVAL && result == NULL);
  result = NULL;
  rc = fornet("127.0.0.1", "80", &hints, 50, 0, &result);
  check("android_getaddrinfofornet: a numeric address with an unknown netId",
        rc == 0 && addrinfo_contract_numeric_list(result));
  release(result);
  struct hostent* host = byname2("127.0.0.1", AF_INET);
  check("gethostbyname2(AF_INET): a numeric IPv4 address",
        host != NULL && host->h_addrtype == AF_INET && host->h_length == 4 && host->h_addr_list[0] != NULL &&
            memcmp(host->h_addr_list[0], "\x7f\x00\x00\x01", 4) == 0 && host->h_addr_list[1] == NULL);
  static const unsigned char loopback6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  host = byname2("::1", AF_INET6);
  check("gethostbyname2(AF_INET6): a numeric IPv6 address",
        host != NULL && host->h_addrtype == AF_INET6 && host->h_length == 16 && host->h_addr_list[0] != NULL &&
            memcmp(host->h_addr_list[0], loopback6, 16) == 0 && host->h_addr_list[1] == NULL &&
            host->h_aliases != NULL && host->h_aliases[0] == NULL && host->h_name != NULL &&
            strcmp(host->h_name, "::1") == 0);
  errno = 0;
  check("gethostbyname2: another family is EAFNOSUPPORT (NETDB_INTERNAL)",
        byname2("::1", AF_UNIX) == NULL && errno == EAFNOSUPPORT && h_errno == NETDB_INTERNAL);
  host = bynamefornet("::1", AF_INET6, 0, 0);
  check("android_gethostbynamefornet: NETID_UNSET", host != NULL && host->h_length == 16 &&
                                                        host->h_addr_list[0] != NULL &&
                                                        memcmp(host->h_addr_list[0], loopback6, 16) == 0);
  errno = 0;
  check("android_gethostbynamefornet: an unknown netId is EINVAL for a name",
        bynamefornet("localhost", AF_INET6, 50, 0) == NULL && errno == EINVAL && h_errno == NETDB_INTERNAL);
  errno = 0;
  check("android_gethostbyaddrfornet: an unknown netId is EINVAL",
        byaddrfornet(loopback6, 16, AF_INET6, 50, 0) == NULL && errno == EINVAL);
}
