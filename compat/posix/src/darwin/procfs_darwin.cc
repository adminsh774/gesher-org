// gesher-base: /proc and /sys on Darwin, synthesized from sysctl, libproc
// and mach task info. Files are snapshots: Open() renders the content
// into an anonymous shm file and registers the fd so fstat, getdents and
// /proc/self/fd/<n> keep reporting the virtual name, as Linux's do.
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../internal.h"
#include <gesher/ptrace_state.h>
#include "../system_linker.h"
#include "../revocable_internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

extern "C" {
uint64_t mach_absolute_time(void);
uint64_t mach_continuous_time(void);
struct mach_timebase_info {
  uint32_t numer;
  uint32_t denom;
};
int mach_timebase_info(struct mach_timebase_info* info);
}

namespace gesher {
namespace procfs {
namespace {

struct VirtualFd {
  std::string linux_path;
  unsigned type = S_IFREG;
  unsigned mode = 0444;
};

std::mutex g_mutex;
std::map<int, VirtualFd> g_virtual_fds;

int64_t MachToNs(uint64_t mach) {
  static struct mach_timebase_info info = [] {
    struct mach_timebase_info value{};
    mach_timebase_info(&value);
    return value;
  }();
  return static_cast<int64_t>(static_cast<__int128>(mach) * info.numer / info.denom);
}

int64_t BootTimeNs() {
  struct timeval boot{};
  size_t length = sizeof(boot);
  int mib[2] = {CTL_KERN, KERN_BOOTTIME};
  if (sysctl(mib, 2, &boot, &length, nullptr, 0) != 0) return 0;
  return boot.tv_sec * 1000000000LL + boot.tv_usec * 1000;
}

int64_t ProcessStartNs(pid_t pid) {
  struct proc_bsdinfo info{};
  if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) <= 0) return BootTimeNs();
  return info.pbi_start_tvsec * 1000000000LL + info.pbi_start_tvusec * 1000;
}

std::string SysctlString(const char* name) {
  size_t length = 0;
  if (sysctlbyname(name, nullptr, &length, nullptr, 0) != 0) return {};
  std::string value(length, '\0');
  if (sysctlbyname(name, value.data(), &length, nullptr, 0) != 0) return {};
  while (!value.empty() && value.back() == '\0') value.pop_back();
  return value;
}

int64_t SysctlInt(const char* name, int64_t fallback = 0) {
  int64_t value = 0;
  size_t length = sizeof(value);
  if (sysctlbyname(name, &value, &length, nullptr, 0) != 0) return fallback;
  return value;
}

bool SysctlFlag(const char* name) { return SysctlInt(name, 0) != 0; }

std::string Format(const char* format, ...) {
  char buffer[4096];
  va_list args;
  va_start(args, format);
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  return buffer;
}

// ------------------------------------------------------------ path parsing

struct Parsed {
  bool valid = false;
  bool is_sys = false;
  pid_t pid = 0;         // 0 = not a pid directory
  bool self = false;
  std::string rest;      // after /proc/<pid>/ or /proc/
  std::string full;      // normalized name as MapPath produced it
};

Parsed Parse(const HostPath& name) {
  Parsed parsed;
  parsed.full = name;
  if (name.rfind("proc/", 0) == 0) {
    std::string rest = name.substr(5);
    size_t slash = rest.find('/');
    std::string first = slash == std::string::npos ? rest : rest.substr(0, slash);
    if (first == "self" || first == "thread-self") {
      parsed.pid = getpid();
      parsed.self = true;
      parsed.rest = slash == std::string::npos ? "" : rest.substr(slash + 1);
      parsed.valid = true;
      return parsed;
    }
    char* end = nullptr;
    long pid = strtol(first.c_str(), &end, 10);
    if (end != first.c_str() && *end == '\0' && pid > 0) {
      parsed.pid = static_cast<pid_t>(pid);
      parsed.self = pid == getpid();
      parsed.rest = slash == std::string::npos ? "" : rest.substr(slash + 1);
      parsed.valid = true;
      return parsed;
    }
    parsed.rest = rest;
    parsed.valid = true;
    return parsed;
  }
  if (name.rfind("sys/", 0) == 0) {
    parsed.is_sys = true;
    parsed.rest = name.substr(4);
    parsed.valid = true;
    return parsed;
  }
  if (name == "etc/timezone") {
    parsed.valid = true;
    parsed.rest = "etc/timezone";
    return parsed;
  }
  return parsed;
}

bool PidExists(pid_t pid) {
  return proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, nullptr, 0) > 0 || pid == getpid();
}

std::string ProcessName(pid_t pid) {
  char buffer[PROC_PIDPATHINFO_MAXSIZE];
  if (proc_pidpath(pid, buffer, sizeof(buffer)) > 0) {
    const char* slash = strrchr(buffer, '/');
    return slash != nullptr ? slash + 1 : buffer;
  }
  struct proc_bsdinfo info{};
  if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) > 0) return info.pbi_name;
  return "unknown";
}

std::string ProcessPath(pid_t pid) {
  char buffer[PROC_PIDPATHINFO_MAXSIZE];
  if (proc_pidpath(pid, buffer, sizeof(buffer)) > 0) return buffer;
  return {};
}

std::string ProcessCwd(pid_t pid) {
  struct proc_vnodepathinfo info{};
  if (proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &info, sizeof(info)) > 0) {
    return info.pvi_cdir.vip_path;
  }
  return "/";
}

// ------------------------------------------------------------ content: process files

std::string StatusContent(pid_t pid) {
  struct proc_bsdinfo bsd{};
  proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof(bsd));
  struct proc_taskinfo task{};
  proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &task, sizeof(task));
  std::string state = "S (sleeping)";
  if (bsd.pbi_status == SRUN) state = "R (running)";
  if (bsd.pbi_status == SSTOP) state = "T (stopped)";
  if (bsd.pbi_status == SZOMB) state = "Z (zombie)";
  std::string out;
  out += Format("Name:\t%s\n", ProcessName(pid).c_str());
  out += "Umask:\t0022\n";
  out += Format("State:\t%s\n", state.c_str());
  out += Format("Tgid:\t%d\nPid:\t%d\nPPid:\t%d\n", pid, pid, bsd.pbi_ppid);
  out += Format("TracerPid:\t%d\n", pid == getpid() ? ptrace::TracerPid() : 0);
  out += Format("Uid:\t%d\t%d\t%d\t%d\n", bsd.pbi_uid, bsd.pbi_uid, bsd.pbi_uid, bsd.pbi_uid);
  out += Format("Gid:\t%d\t%d\t%d\t%d\n", bsd.pbi_gid, bsd.pbi_gid, bsd.pbi_gid, bsd.pbi_gid);
  out += Format("VmSize:\t%llu kB\n", task.pti_virtual_size / 1024);
  out += Format("VmRSS:\t%llu kB\n", task.pti_resident_size / 1024);
  out += Format("Threads:\t%d\n", task.pti_threadnum);
  out += "SigQ:\t0/0\nSigPnd:\t0000000000000000\nShdPnd:\t0000000000000000\n";
  out += "SigBlk:\t0000000000000000\nSigIgn:\t0000000000000000\nSigCgt:\t0000000000000000\n";
  out += "CapInh:\t0000000000000000\nCapPrm:\t0000000000000000\nCapEff:\t0000000000000000\n";
  out += "CapBnd:\t0000000000000000\nCapAmb:\t0000000000000000\n";
  out += "NoNewPrivs:\t0\nSeccomp:\t0\n";
  return out;
}

std::string StatContent(pid_t pid) {
  struct proc_bsdinfo bsd{};
  proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof(bsd));
  struct proc_taskinfo task{};
  proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &task, sizeof(task));
  char state = 'S';
  if (bsd.pbi_status == SRUN) state = 'R';
  if (bsd.pbi_status == SSTOP) state = 'T';
  if (bsd.pbi_status == SZOMB) state = 'Z';
  int64_t start_ticks = (ProcessStartNs(pid) - BootTimeNs()) / 10000000;  // USER_HZ 100
  if (start_ticks < 0) start_ticks = 0;
  uint64_t utime_ticks = task.pti_total_user / 10000000;
  uint64_t stime_ticks = task.pti_total_system / 10000000;
  return Format(
      "%d (%s) %c %d %d %d 0 -1 4194304 %llu 0 0 0 %llu %llu 0 0 20 0 %d 0 %lld %llu %llu "
      "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
      pid, ProcessName(pid).c_str(), state, bsd.pbi_ppid, bsd.pbi_pgid, bsd.pbi_pgid,
      task.pti_faults, utime_ticks, stime_ticks, task.pti_threadnum,
      static_cast<long long>(start_ticks), task.pti_virtual_size,
      task.pti_resident_size / 4096);
}

std::string StatmContent(pid_t pid) {
  struct proc_taskinfo task{};
  proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &task, sizeof(task));
  uint64_t pages = task.pti_virtual_size / 4096;
  uint64_t resident = task.pti_resident_size / 4096;
  return Format("%llu %llu 0 0 0 %llu 0\n", pages, resident, resident);
}

std::string CmdlineContent(pid_t pid) {
  int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
  size_t length = 0;
  if (sysctl(mib, 3, nullptr, &length, nullptr, 0) != 0) return ProcessPath(pid) + '\0';
  std::vector<char> buffer(length);
  if (sysctl(mib, 3, buffer.data(), &length, nullptr, 0) != 0) return ProcessPath(pid) + '\0';
  // Layout: argc (int), exec path, padding, argv..., env...
  if (length < sizeof(int)) return {};
  int argc = *reinterpret_cast<int*>(buffer.data());
  const char* at = buffer.data() + sizeof(int);
  const char* end = buffer.data() + length;
  at += strlen(at) + 1;
  while (at < end && *at == '\0') ++at;
  std::string out;
  for (int i = 0; i < argc && at < end; ++i) {
    out += at;
    out += '\0';
    at += strlen(at) + 1;
  }
  return out;
}

std::string EnvironContent(pid_t pid) {
  if (pid != getpid()) return {};
  std::string out;
  using EnvironFn = char*** (*)();
  static EnvironFn environ_fn = host::Resolve<EnvironFn>("_NSGetEnviron");
  for (char** entry = *environ_fn(); *entry != nullptr; ++entry) {
    out += *entry;
    out += '\0';
  }
  return out;
}

std::string MapsContent(pid_t pid) {
  if (pid != getpid()) return {};
  std::string out;
  mach_vm_address_t address = 0;
  while (true) {
    mach_vm_size_t size = 0;
    vm_region_submap_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    natural_t depth = 0;
    kern_return_t result = mach_vm_region_recurse(mach_task_self(), &address, &size, &depth,
                                                  reinterpret_cast<vm_region_recurse_info_t>(&info),
                                                  &count);
    if (result != KERN_SUCCESS) break;
    char perms[5] = {'-', '-', '-', 'p', '\0'};
    if (info.protection & VM_PROT_READ) perms[0] = 'r';
    if (info.protection & VM_PROT_WRITE) perms[1] = 'w';
    if (info.protection & VM_PROT_EXECUTE) perms[2] = 'x';
    int mapped_private = MappedViewPrivate(reinterpret_cast<const void*>(address));
    if (mapped_private == 0) perms[3] = 's';
    std::string pathname;
    uint64_t offset = info.offset;
    char path_buffer[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_regionfilename(pid, address, path_buffer, sizeof(path_buffer)) > 0) {
      pathname = path_buffer;
    }
    out += Format("%llx-%llx %s %08llx 00:00 0 %s\n", address, address + size, perms, offset,
                  pathname.c_str());
    address += size;
    if (size == 0) break;
  }
  return out;
}

std::string AuxvContent(pid_t pid) {
  if (pid != getpid()) return {};
  std::string out;
  auto add = [&](uint64_t type, uint64_t value) {
    out.append(reinterpret_cast<const char*>(&type), sizeof(type));
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
  };
  add(6, 16384);   // AT_PAGESZ (Apple Silicon page size)
  add(16, gesher_auxv_hwcap());
  add(26, gesher_auxv_hwcap2());
  add(25, reinterpret_cast<uint64_t>(gesher_auxv_random()));
  add(15, reinterpret_cast<uint64_t>(gesher_auxv_platform()));
  add(31, reinterpret_cast<uint64_t>(gesher_auxv_execfn()));
  add(0, 0);  // AT_NULL
  return out;
}

struct HostStatfs {
  uint32_t f_bsize;
  int32_t f_iosize;
  uint64_t f_blocks;
  uint64_t f_bfree;
  uint64_t f_bavail;
  uint64_t f_files;
  uint64_t f_ffree;
  uint64_t f_favail;
  uint32_t f_fsid[2];
  uint32_t f_owner;
  uint32_t f_type;
  uint32_t f_flags;
  uint32_t f_fssubtype;
  char f_fstypename[16];
  char f_mntonname[1024];
  char f_mntfromname[1024];
  uint32_t f_flags_ext;
  uint32_t f_reserved[7];
};

std::string MountinfoContent(pid_t pid) {
  (void)pid;
  std::string out;
  using Fn = int (*)(HostStatfs**, int);
  static Fn getmntinfo_fn = host::Resolve<Fn>("getmntinfo");
  HostStatfs* mounts = nullptr;
  int count = getmntinfo_fn(&mounts, 2 /* MNT_NOWAIT */);
  int id = 1;
  for (int i = 0; i < count; ++i) {
    out += Format("%d 0 0:0 / %s rw,relatime - %s %s rw\n", id++, mounts[i].f_mntonname,
                  mounts[i].f_fstypename, mounts[i].f_mntfromname);
  }
  if (out.empty()) out = "1 0 0:0 / / rw,relatime - apfs /dev/disk1s1 rw\n";
  return out;
}

struct HostIfData {
  unsigned char ifi_type;
  unsigned char ifi_typelen;
  unsigned char ifi_physical;
  unsigned char ifi_addrlen;
  unsigned char ifi_hdrlen;
  unsigned char ifi_recvquota;
  unsigned char ifi_xmitquota;
  unsigned char ifi_unused1;
  uint32_t ifi_mtu;
  uint32_t ifi_metric;
  uint32_t ifi_baudrate;
  uint32_t ifi_ipackets;
  uint32_t ifi_ierrors;
  uint32_t ifi_opackets;
  uint32_t ifi_oerrors;
  uint32_t ifi_collisions;
  uint32_t ifi_ibytes;
  uint32_t ifi_obytes;
  uint32_t ifi_imcasts;
  uint32_t ifi_omcasts;
  uint32_t ifi_iqdrops;
  uint32_t ifi_noproto;
  uint32_t ifi_recvtiming;
  uint32_t ifi_xmittiming;
  uint64_t ifi_lastchange_tvsec;
  uint64_t ifi_lastchange_tvusec;
  uint32_t ifi_unused2;
  uint32_t ifi_hwassist;
  uint32_t ifi_reserved1;
  uint32_t ifi_reserved2;
};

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

std::string NetDevContent() {
  std::string out =
      "Inter-|   Receive                                                |  Transmit\n"
      " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs "
      "drop fifo colls carrier compressed\n";
  struct ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return out;
  for (struct ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
    if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != 18 /* AF_LINK */) continue;
    const auto* data = static_cast<const HostIfData*>(entry->ifa_data);
    uint64_t rx_bytes = data != nullptr ? data->ifi_ibytes : 0;
    uint64_t rx_packets = data != nullptr ? data->ifi_ipackets : 0;
    uint64_t rx_errors = data != nullptr ? data->ifi_ierrors : 0;
    uint64_t tx_bytes = data != nullptr ? data->ifi_obytes : 0;
    uint64_t tx_packets = data != nullptr ? data->ifi_opackets : 0;
    uint64_t tx_errors = data != nullptr ? data->ifi_oerrors : 0;
    out += Format("%6s: %llu %llu %llu 0 0 0 0 0 %llu %llu %llu 0 0 0 0 0\n", entry->ifa_name,
                  rx_bytes, rx_packets, rx_errors, tx_bytes, tx_packets, tx_errors);
  }
  freeifaddrs(list);
  return out;
}

}  // namespace
}  // namespace procfs
}  // namespace gesher

namespace gesher {
namespace procfs {
namespace {

// ------------------------------------------------------------ content: system files

std::string CpuinfoContent() {
  std::string brand = SysctlString("machdep.cpu.brand_string");
  int64_t cores = SysctlInt("hw.ncpu", 1);
  std::string features = "fp asimd evtstrm";
  if (SysctlFlag("hw.optional.arm.FEAT_AES")) features += " aes";
  if (SysctlFlag("hw.optional.arm.FEAT_PMULL")) features += " pmull";
  if (SysctlFlag("hw.optional.arm.FEAT_SHA1")) features += " sha1";
  if (SysctlFlag("hw.optional.arm.FEAT_SHA256")) features += " sha2";
  if (SysctlFlag("hw.optional.arm.FEAT_CRC32")) features += " crc32";
  if (SysctlFlag("hw.optional.arm.FEAT_LSE")) features += " atomics";
  if (SysctlFlag("hw.optional.arm.FEAT_FP16")) features += " fphp asimdhp";
  if (SysctlFlag("hw.optional.arm.FEAT_RDM")) features += " asimdrdm";
  if (SysctlFlag("hw.optional.arm.FEAT_LRCPC")) features += " lrcpc";
  if (SysctlFlag("hw.optional.arm.FEAT_DotProd")) features += " asimddp";
  if (SysctlFlag("hw.optional.arm.FEAT_SHA512")) features += " sha512";
  if (SysctlFlag("hw.optional.arm.FEAT_SHA3")) features += " sha3";
  std::string out;
  for (int64_t i = 0; i < cores; ++i) {
    out += Format("processor\t: %lld\n", i);
    out += "BogoMIPS\t: 48.00\n";
    out += Format("Features\t: %s\n", features.c_str());
    out += "CPU implementer\t: 0x61\nCPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0x000\nCPU revision\t: 0\n\n";
  }
  out += Format("Hardware\t: %s\n", brand.empty() ? "Apple Silicon" : brand.c_str());
  return out;
}

std::string MeminfoContent() {
  int64_t total = SysctlInt("hw.memsize", 0);
  vm_statistics64_data_t stats{};
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats),
                    &count);
  int64_t page = 16384;
  int64_t free_bytes = stats.free_count * page;
  int64_t available = (stats.free_count + stats.inactive_count + stats.purgeable_count) * page;
  int64_t cached = stats.external_page_count * page;
  std::string out;
  out += Format("MemTotal:       %lld kB\n", total / 1024);
  out += Format("MemFree:        %lld kB\n", free_bytes / 1024);
  out += Format("MemAvailable:   %lld kB\n", available / 1024);
  out += Format("Buffers:        0 kB\nCached:         %lld kB\n", cached / 1024);
  out += "SwapCached:     0 kB\nActive:         0 kB\nInactive:       0 kB\n";
  out += "SwapTotal:      0 kB\nSwapFree:       0 kB\nDirty:          0 kB\nWriteback:      0 kB\n";
  out += "AnonPages:      0 kB\nMapped:         0 kB\nShmem:          0 kB\n";
  out += Format("Slab:           %lld kB\n", stats.wire_count * page / 1024);
  out += "SReclaimable:   0 kB\nSUnreclaim:     0 kB\nKernelStack:    0 kB\nPageTables:     0 kB\n";
  out += "CommitLimit:    0 kB\nCommitted_AS:   0 kB\nVmallocTotal:   0 kB\nVmallocUsed:    0 kB\n";
  return out;
}

std::string ProcStatContent() {
  host_cpu_load_info_data_t load{};
  mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
  host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load),
                  &count);
  uint64_t user = load.cpu_ticks[CPU_STATE_USER];
  uint64_t system = load.cpu_ticks[CPU_STATE_SYSTEM];
  uint64_t idle = load.cpu_ticks[CPU_STATE_IDLE];
  uint64_t nice = load.cpu_ticks[CPU_STATE_NICE];
  std::string out;
  out += Format("cpu  %llu %llu %llu %llu 0 0 0 0 0 0\n", user, nice, system, idle);
  int64_t cores = SysctlInt("hw.ncpu", 1);
  for (int64_t i = 0; i < cores; ++i) {
    out += Format("cpu%lld %llu %llu %llu %llu 0 0 0 0 0 0\n", i, user / cores, nice / cores,
                  system / cores, idle / cores);
  }
  out += Format("btime %lld\n", BootTimeNs() / 1000000000LL);
  out += "processes 0\nprocs_running 1\nprocs_blocked 0\n";
  return out;
}

std::string UptimeContent() {
  int64_t uptime_ns = MachToNs(mach_continuous_time());
  struct timeval now{};
  gettimeofday(&now, nullptr);
  int64_t boot_ns = BootTimeNs();
  int64_t wall_uptime = now.tv_sec * 1000000000LL + now.tv_usec * 1000 - boot_ns;
  if (wall_uptime > uptime_ns) uptime_ns = wall_uptime;
  return Format("%lld.%02lld %lld.%02lld\n", uptime_ns / 1000000000LL,
                (uptime_ns / 10000000) % 100, uptime_ns / 1000000000LL,
                (uptime_ns / 10000000) % 100);
}

std::string VersionContent() {
  return "Linux version 6.1.0-gesher (gesher@mac) (Apple clang) #1 SMP PREEMPT\n";
}

std::string LoadavgContent() {
  double loads[3] = {0, 0, 0};
  getloadavg(loads, 3);
  return Format("%.2f %.2f %.2f 1/1 1\n", loads[0], loads[1], loads[2]);
}

std::string HostnameContent() {
  char buffer[256] = {};
  gethostname(buffer, sizeof(buffer));
  return std::string(buffer) + "\n";
}

std::string TimezoneContent() {
  char buffer[1024];
  ssize_t n = readlink("/etc/localtime", buffer, sizeof(buffer) - 1);
  if (n > 0) {
    buffer[n] = '\0';
    std::string path = buffer;
    const std::string marker = "zoneinfo/";
    size_t at = path.find(marker);
    if (at != std::string::npos) return path.substr(at + marker.size()) + "\n";
  }
  return "Etc/UTC\n";
}

std::string SysCpuContent(const std::string& rest) {
  int64_t cores = SysctlInt("hw.ncpu", 1);
  if (rest == "devices/system/cpu/online" || rest == "devices/system/cpu/present" ||
      rest == "devices/system/cpu/possible") {
    return Format("0-%lld\n", cores - 1);
  }
  if (rest == "devices/system/cpu/kernel_max") return Format("%lld\n", cores - 1);
  if (rest.rfind("devices/system/cpu/cpu", 0) == 0) {
    if (rest.find("cpuinfo_max_freq") != std::string::npos ||
        rest.find("scaling_max_freq") != std::string::npos ||
        rest.find("scaling_cur_freq") != std::string::npos) {
      int64_t freq = SysctlInt("hw.cpufrequency_max", 0);
      if (freq == 0) freq = SysctlInt("hw.cpufrequency", 3200000000LL);
      return Format("%lld\n", freq / 1000);
    }
    if (rest.find("cpuinfo_min_freq") != std::string::npos) return "600000\n";
    if (rest.find("topology/core_id") != std::string::npos) return "0\n";
    if (rest.find("topology/physical_package_id") != std::string::npos) return "0\n";
    if (rest.find("topology/cluster_id") != std::string::npos) return "0\n";
    if (rest.find("cpufreq/scaling_governor") != std::string::npos) return "performance\n";
    if (rest.find("online") != std::string::npos) return "1\n";
  }
  return {};
}

std::string SysNetContent(const std::string& rest) {
  // class/net/<if>/<file>
  const std::string prefix = "class/net/";
  if (rest.rfind(prefix, 0) != 0) return {};
  std::string tail = rest.substr(prefix.size());
  size_t slash = tail.find('/');
  if (slash == std::string::npos) return {};
  std::string iface = tail.substr(0, slash);
  std::string file = tail.substr(slash + 1);
  struct ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return {};
  std::string out;
  for (struct ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
    if (iface != entry->ifa_name) continue;
    if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != 18 /* AF_LINK */) continue;
    const auto* dl = reinterpret_cast<const HostSockaddrDl*>(entry->ifa_addr);
    const auto* data = static_cast<const HostIfData*>(entry->ifa_data);
    if (file == "address" && dl->sdl_alen == 6) {
      const unsigned char* mac = DlAddr(dl);
      out = Format("%02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4],
                   mac[5]);
    } else if (file == "mtu" && data != nullptr) {
      out = Format("%u\n", data->ifi_mtu);
    } else if (file == "operstate") {
      out = (entry->ifa_flags & IFF_RUNNING) ? "up\n" : "down\n";
    } else if (file == "flags") {
      out = Format("0x%x\n", entry->ifa_flags);
    } else if (file == "ifindex") {
      out = Format("%u\n", if_nametoindex(iface.c_str()));
    } else if (file == "type") {
      out = (entry->ifa_flags & IFF_LOOPBACK) ? "772\n" : "1\n";
    } else if (file == "statistics/rx_bytes" && data != nullptr) {
      out = Format("%llu\n", data->ifi_ibytes);
    } else if (file == "statistics/tx_bytes" && data != nullptr) {
      out = Format("%llu\n", data->ifi_obytes);
    } else if (file == "statistics/rx_packets" && data != nullptr) {
      out = Format("%llu\n", data->ifi_ipackets);
    } else if (file == "statistics/tx_packets" && data != nullptr) {
      out = Format("%llu\n", data->ifi_opackets);
    }
    break;
  }
  freeifaddrs(list);
  return out;
}

// ------------------------------------------------------------ file table

struct FileSpec {
  unsigned type = 0;      // S_IFREG/S_IFDIR/S_IFLNK, 0 = absent
  unsigned mode = 0444;
  std::string content;    // for files
  std::string link;       // for links
};

FileSpec DescribeFile(const Parsed& parsed);

std::vector<Entry> ListDir(const Parsed& parsed) {
  std::vector<Entry> entries;
  auto add = [&](const char* name, unsigned char type) {
    entries.push_back(Entry{name, type});
  };
  if (parsed.is_sys) {
    if (parsed.rest.empty()) {
      add("devices", DT_DIR);
      add("class", DT_DIR);
      add("block", DT_DIR);
      add("bus", DT_DIR);
      add("kernel", DT_DIR);
      add("module", DT_DIR);
      add("power", DT_DIR);
    } else if (parsed.rest == "devices/system/cpu") {
      add("online", DT_REG);
      add("present", DT_REG);
      add("possible", DT_REG);
      add("kernel_max", DT_REG);
      int64_t cores = SysctlInt("hw.ncpu", 1);
      for (int64_t i = 0; i < cores; ++i) {
        entries.push_back(Entry{Format("cpu%lld", i), DT_DIR});
      }
    } else if (parsed.rest == "class/net") {
      struct ifaddrs* list = nullptr;
      if (getifaddrs(&list) == 0) {
        for (struct ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
          if (entry->ifa_addr != nullptr && entry->ifa_addr->sa_family == 18 /* AF_LINK */) {
            entries.push_back(Entry{entry->ifa_name, DT_LNK});
          }
        }
        freeifaddrs(list);
      }
    } else if (parsed.rest.rfind("class/net/", 0) == 0) {
      add("address", DT_REG);
      add("mtu", DT_REG);
      add("operstate", DT_REG);
      add("flags", DT_REG);
      add("ifindex", DT_REG);
      add("type", DT_REG);
      add("statistics", DT_DIR);
    }
    return entries;
  }
  if (parsed.pid != 0) {
    if (parsed.rest.empty()) {
      for (const char* name : {"status", "stat", "statm", "cmdline", "environ", "maps", "smaps",
                               "auxv", "mountinfo", "mounts", "oom_score_adj", "oom_score",
                               "wchan", "stack", "syscall", "personality", "limits", "io",
                               "sched", "cgroup", "attr"}) {
        add(name, DT_REG);
      }
      for (const char* name : {"exe", "cwd", "root"}) add(name, DT_LNK);
      for (const char* name : {"fd", "fdinfo", "task", "net", "map_files"}) add(name, DT_DIR);
    } else if (parsed.rest == "fd" || parsed.rest == "fdinfo") {
      if (parsed.pid == getpid()) {
        for (int fd = 0; fd < 4096; ++fd) {
          if (host::fcntl()(fd, F_GETFD) >= 0) {
            entries.push_back(Entry{std::to_string(fd), DT_LNK});
          }
        }
      } else {
        struct proc_fdinfo fds[256];
        int bytes = proc_pidinfo(parsed.pid, PROC_PIDLISTFDS, 0, fds, sizeof(fds));
        int count = bytes > 0 ? bytes / static_cast<int>(sizeof(struct proc_fdinfo)) : 0;
        for (int i = 0; i < count; ++i) {
          entries.push_back(Entry{std::to_string(fds[i].proc_fd), DT_LNK});
        }
      }
    } else if (parsed.rest == "task") {
      if (parsed.pid == getpid()) {
        for (pid_t tid : gesher::ListLinuxTids()) {
          entries.push_back(Entry{std::to_string(tid), DT_DIR});
        }
      } else {
        entries.push_back(Entry{std::to_string(parsed.pid), DT_DIR});
      }
    } else if (parsed.rest == "net") {
      add("dev", DT_REG);
      add("tcp", DT_REG);
      add("tcp6", DT_REG);
      add("udp", DT_REG);
      add("udp6", DT_REG);
      add("route", DT_REG);
      add("if_inet6", DT_REG);
    }
    return entries;
  }
  if (parsed.rest.empty()) {
    for (const char* name : {"cpuinfo", "meminfo", "uptime", "version", "stat", "loadavg",
                             "cmdline", "filesystems", "mounts", "swaps", "vmstat", "diskstats",
                             "interrupts", "softirqs", "kallsyms", "modules", "partitions",
                             "crypto", "keys", "key-users", "sched_debug", "timer_list"}) {
      add(name, DT_REG);
    }
    add("self", DT_LNK);
    add("thread-self", DT_LNK);
    for (const char* name : {"sys", "net", "tty", "bus", "fs", "driver", "irq", "pressure"}) {
      add(name, DT_DIR);
    }
    int pids[512];
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));
    int count = bytes > 0 ? bytes / static_cast<int>(sizeof(int)) : 0;
    for (int i = 0; i < count; ++i) {
      if (pids[i] > 0) entries.push_back(Entry{std::to_string(pids[i]), DT_DIR});
    }
  } else if (parsed.rest == "sys") {
    add("kernel", DT_DIR);
    add("vm", DT_DIR);
    add("fs", DT_DIR);
    add("net", DT_DIR);
    add("debug", DT_DIR);
    add("dev", DT_DIR);
  } else if (parsed.rest == "sys/kernel") {
    add("hostname", DT_REG);
    add("osrelease", DT_REG);
    add("ostype", DT_REG);
    add("version", DT_REG);
    add("random", DT_DIR);
    add("pid_max", DT_REG);
    add("threads-max", DT_REG);
    add("cap_last_cap", DT_REG);
    add("dmesg_restrict", DT_REG);
    add("kptr_restrict", DT_REG);
    add("perf_event_paranoid", DT_REG);
    add("yama", DT_DIR);
  } else if (parsed.rest == "net") {
    add("dev", DT_REG);
    add("tcp", DT_REG);
    add("tcp6", DT_REG);
    add("udp", DT_REG);
    add("udp6", DT_REG);
    add("route", DT_REG);
    add("if_inet6", DT_REG);
  }
  return entries;
}

FileSpec DescribeFile(const Parsed& parsed) {
  FileSpec spec;
  if (!parsed.valid) return spec;
  if (parsed.rest == "etc/timezone") {
    spec.type = S_IFREG;
    spec.content = TimezoneContent();
    return spec;
  }
  if (parsed.is_sys) {
    std::string content = SysCpuContent(parsed.rest);
    if (content.empty()) content = SysNetContent(parsed.rest);
    if (!content.empty()) {
      spec.type = S_IFREG;
      spec.content = content;
      return spec;
    }
    std::vector<Entry> entries = ListDir(parsed);
    if (!entries.empty() || parsed.rest.empty() || parsed.rest == "devices" ||
        parsed.rest == "devices/system" || parsed.rest == "class" || parsed.rest == "block" ||
        parsed.rest == "bus" || parsed.rest == "kernel" || parsed.rest == "module" ||
        parsed.rest == "power") {
      spec.type = S_IFDIR;
      spec.mode = 0555;
    }
    return spec;
  }
  if (parsed.pid != 0) {
    if (!PidExists(parsed.pid)) return spec;
    if (parsed.rest.empty()) {
      spec.type = S_IFDIR;
      spec.mode = 0555;
      return spec;
    }
    const std::string& rest = parsed.rest;
    if (rest == "exe") {
      spec.type = S_IFLNK;
      spec.mode = 0777;
      spec.link = ProcessPath(parsed.pid);
      return spec;
    }
    if (rest == "cwd") {
      spec.type = S_IFLNK;
      spec.mode = 0777;
      spec.link = ProcessCwd(parsed.pid);
      return spec;
    }
    if (rest == "root") {
      spec.type = S_IFLNK;
      spec.mode = 0777;
      spec.link = "/";
      return spec;
    }
    if (rest.rfind("fd/", 0) == 0) {
      int fd = atoi(rest.c_str() + 3);
      spec.type = S_IFLNK;
      spec.mode = 0700;
      if (parsed.pid == getpid()) {
        char buffer[PROC_PIDPATHINFO_MAXSIZE];
        if (fcntl(fd, 50 /* F_GETPATH */, buffer) == 0) {
          spec.link = buffer;
        } else {
          struct stat st;
          if (host::fstat()(fd, &st) == 0) {
            spec.link = Format(S_ISFIFO(st.st_mode) ? "pipe:[%llu]" : "socket:[%llu]",
                               static_cast<unsigned long long>(st.st_ino));
          } else {
            spec.type = 0;
          }
        }
      } else {
        spec.link = Format("socket:[%d]", fd);
      }
      return spec;
    }
    if (rest.rfind("fdinfo/", 0) == 0) {
      int fd = atoi(rest.c_str() + 7);
      spec.type = S_IFREG;
      int flags = parsed.pid == getpid() ? GetFileStatusFlags(fd) : 0;
      off_t pos = parsed.pid == getpid() ? host::lseek()(fd, 0, SEEK_CUR) : 0;
      spec.content = Format("pos:\t%lld\nflags:\t0%o\nmnt_id:\t1\n", static_cast<long long>(pos),
                            flags < 0 ? 0 : flags);
      return spec;
    }
    spec.type = S_IFREG;
    if (rest == "status") spec.content = StatusContent(parsed.pid);
    else if (rest == "stat") spec.content = StatContent(parsed.pid);
    else if (rest == "statm") spec.content = StatmContent(parsed.pid);
    else if (rest == "cmdline") spec.content = CmdlineContent(parsed.pid);
    else if (rest == "environ") spec.content = EnvironContent(parsed.pid);
    else if (rest == "maps" || rest == "smaps") spec.content = MapsContent(parsed.pid);
    else if (rest == "auxv") spec.content = AuxvContent(parsed.pid);
    else if (rest == "mountinfo" || rest == "mounts") spec.content = MountinfoContent(parsed.pid);
    else if (rest == "oom_score_adj") spec.content = "0\n";
    else if (rest == "oom_score") spec.content = "0\n";
    else if (rest == "wchan") spec.content = "0\n";
    else if (rest == "personality") spec.content = "00000000\n";
    else if (rest == "cgroup") spec.content = "0::/\n";
    else if (rest == "limits") spec.content = "Limit                     Soft Limit           Hard Limit           Units\nMax cpu time              unlimited            unlimited            seconds\nMax file size             unlimited            unlimited            bytes\nMax data size             unlimited            unlimited            bytes\nMax stack size            8388608              unlimited            bytes\nMax core file size        0                    unlimited            bytes\nMax resident set          unlimited            unlimited            bytes\nMax processes             4096                 4096                 processes\nMax open files            1048576              1048576              files\nMax locked memory         unlimited            unlimited            bytes\nMax address space         unlimited            unlimited            bytes\nMax file locks            unlimited            unlimited            locks\nMax pending signals       4096                 4096                 signals\nMax msgqueue size         819200               819200               bytes\nMax nice priority         0                    0\nMax realtime priority     0                    0\nMax realtime timeout      unlimited            unlimited            us\n";
    else if (rest == "net/dev") spec.content = NetDevContent();
    else if (rest == "net/tcp" || rest == "net/tcp6" || rest == "net/udp" || rest == "net/udp6") {
      spec.content =
          "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  "
          "timeout inode\n";
    } else if (rest == "net/route") {
      spec.content = "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n";
    } else if (rest == "net/if_inet6") {
      spec.content = "";
    } else if (rest == "fd" || rest == "fdinfo" || rest == "task" || rest == "net" ||
               rest == "map_files") {
      spec.type = S_IFDIR;
      spec.mode = 0555;
      spec.content.clear();
    } else if (rest.rfind("task/", 0) == 0) {
      std::string tail = rest.substr(5);
      size_t slash = tail.find('/');
      if (slash == std::string::npos) {
        spec.type = S_IFDIR;
        spec.mode = 0555;
      } else {
        std::string file = tail.substr(slash + 1);
        if (file == "stat") spec.content = StatContent(parsed.pid);
        else if (file == "status") spec.content = StatusContent(parsed.pid);
        else if (file == "comm") spec.content = ProcessName(parsed.pid) + "\n";
        else if (file == "cmdline") spec.content = CmdlineContent(parsed.pid);
        else spec.type = 0;
      }
    } else {
      spec.type = 0;
    }
    return spec;
  }
  // /proc top level
  const std::string& rest = parsed.rest;
  if (rest.empty()) {
    spec.type = S_IFDIR;
    spec.mode = 0555;
    return spec;
  }
  if (rest == "self" || rest == "thread-self") {
    spec.type = S_IFLNK;
    spec.mode = 0777;
    spec.link = std::to_string(getpid());
    return spec;
  }
  spec.type = S_IFREG;
  if (rest == "cpuinfo") spec.content = CpuinfoContent();
  else if (rest == "meminfo") spec.content = MeminfoContent();
  else if (rest == "uptime") spec.content = UptimeContent();
  else if (rest == "version") spec.content = VersionContent();
  else if (rest == "stat") spec.content = ProcStatContent();
  else if (rest == "loadavg") spec.content = LoadavgContent();
  else if (rest == "cmdline") spec.content = "gesher\n";
  else if (rest == "filesystems") spec.content = "nodev\tsysfs\nnodev\tproc\nnodev\ttmpfs\n\tapfs\n";
  else if (rest == "mounts") spec.content = MountinfoContent(getpid());
  else if (rest == "swaps") spec.content = "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n";
  else if (rest == "vmstat") spec.content = "nr_free_pages 0\nnr_alloc_batch 0\n";
  else if (rest == "diskstats") spec.content = "";
  else if (rest == "interrupts") spec.content = "           CPU0\n";
  else if (rest == "sys/kernel/hostname") spec.content = HostnameContent();
  else if (rest == "sys/kernel/osrelease") spec.content = "6.1.0-gesher\n";
  else if (rest == "sys/kernel/ostype") spec.content = "Linux\n";
  else if (rest == "sys/kernel/version") spec.content = "#1 SMP PREEMPT\n";
  else if (rest == "sys/kernel/pid_max") spec.content = "4194304\n";
  else if (rest == "sys/kernel/threads-max") spec.content = "1048576\n";
  else if (rest == "sys/kernel/cap_last_cap") spec.content = "40\n";
  else if (rest == "sys/kernel/dmesg_restrict") spec.content = "0\n";
  else if (rest == "sys/kernel/kptr_restrict") spec.content = "0\n";
  else if (rest == "sys/kernel/perf_event_paranoid") spec.content = "2\n";
  else if (rest == "sys/kernel/random/boot_id") {
    static std::string boot_id = [] {
      uint32_t random[4];
      arc4random_buf(random, sizeof(random));
      return Format("%08x-%04x-%04x-%04x-%012llx\n", random[0], random[1] & 0xFFFF,
                    (random[1] >> 16) & 0xFFFF, random[2] & 0xFFFF,
                    static_cast<unsigned long long>(random[3]) |
                        (static_cast<unsigned long long>(random[2] >> 16) << 32));
    }();
    spec.content = boot_id;
  } else if (rest == "sys/vm/swappiness") spec.content = "60\n";
  else if (rest == "sys/vm/overcommit_memory") spec.content = "0\n";
  else if (rest == "sys/fs/file-max") spec.content = "1048576\n";
  else if (rest == "net/dev") spec.content = NetDevContent();
  else if (rest == "sys" || rest == "sys/kernel" || rest == "sys/kernel/random" ||
           rest == "sys/kernel/yama" || rest == "sys/vm" || rest == "sys/fs" || rest == "sys/net" ||
           rest == "sys/debug" || rest == "sys/dev" || rest == "net" || rest == "tty" ||
           rest == "bus" || rest == "fs" || rest == "driver" || rest == "irq" ||
           rest == "pressure") {
    spec.type = S_IFDIR;
    spec.mode = 0555;
    spec.content.clear();
  } else {
    spec.type = 0;
  }
  return spec;
}

int MakeSnapshotFd(const std::string& content, const std::string& linux_path, unsigned type,
                   unsigned mode, int flags) {
  char shm_name[64];
  int fd = -1;
  for (int attempt = 0; attempt < 100; ++attempt) {
    snprintf(shm_name, sizeof(shm_name), "/gesher-procfs-%d-%d", getpid(), attempt);
    fd = ::shm_open(shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) break;
    if (errno != EEXIST) break;
  }
  if (fd < 0) return FailWithLastError();
  ::shm_unlink(shm_name);
  if (!content.empty()) {
    ssize_t written = host::write()(fd, content.data(), content.size());
    (void)written;
    host::lseek()(fd, 0, SEEK_SET);
  }
  if (flags & O_CLOEXEC) host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  RegisterOfd(fd, O_RDONLY | (flags & O_NONBLOCK ? O_NONBLOCK : 0));
  std::lock_guard<std::mutex> lock(g_mutex);
  g_virtual_fds[fd] = VirtualFd{linux_path, type, mode};
  return fd;
}

}  // namespace

unsigned Type(const HostPath& name) {
  Parsed parsed = Parse(name);
  return DescribeFile(parsed).type;
}

int Open(const HostPath& name, int flags) {
  Parsed parsed = Parse(name);
  FileSpec spec = DescribeFile(parsed);
  if (spec.type == 0) {
    errno = ENOENT;
    return -1;
  }
  std::string linux_path = LinuxName(name);
  if (spec.type == S_IFLNK) {
    if (flags & O_NOFOLLOW) {
      return MakeSnapshotFd("", linux_path, S_IFLNK, spec.mode, flags);
    }
    // Follow: resolve the target as a procfs name when it stays inside.
    if (spec.link.rfind("/proc/", 0) == 0) {
      return Open(spec.link.substr(1), flags);
    }
    // /proc/self/fd/<n> reopens the file, retaining any revocation
    // capability (procfs.cc on Win32).
    int link_fd = FdOfLink(name);
    if (link_fd >= 0) {
      if (FdIsRevocable(link_fd)) return ReopenRevocableFileDescription(link_fd, flags);
      if (!spec.link.empty() && spec.link[0] == '/') {
        return OpenMapped(spec.link.c_str(), flags, 0);
      }
    }
    errno = ENOENT;
    return -1;
  }
  if ((flags & O_ACCMODE) != O_RDONLY) {
    errno = EACCES;
    return -1;
  }
  if (spec.type == S_IFDIR) {
    if (!(flags & O_DIRECTORY) && (flags & O_ACCMODE) != O_RDONLY) {
      errno = EISDIR;
      return -1;
    }
    return MakeSnapshotFd("", linux_path, S_IFDIR, spec.mode, flags);
  }
  return MakeSnapshotFd(spec.content, linux_path, S_IFREG, spec.mode, flags);
}

bool List(const HostPath& name, std::vector<Entry>* entries) {
  Parsed parsed = Parse(name);
  FileSpec spec = DescribeFile(parsed);
  if (spec.type != S_IFDIR) {
    errno = spec.type == 0 ? ENOENT : ENOTDIR;
    return false;
  }
  *entries = ListDir(parsed);
  return true;
}

bool ReadLink(const HostPath& name, std::string* target) {
  Parsed parsed = Parse(name);
  FileSpec spec = DescribeFile(parsed);
  if (spec.type != S_IFLNK) {
    errno = spec.type == 0 ? ENOENT : EINVAL;
    return false;
  }
  *target = spec.link;
  return true;
}

int FdOfLink(const HostPath& name) {
  Parsed parsed = Parse(name);
  if (parsed.pid != 0 && parsed.rest.rfind("fd/", 0) == 0) {
    int fd = atoi(parsed.rest.c_str() + 3);
    if (parsed.pid == getpid() && host::fcntl()(fd, F_GETFD) >= 0) return fd;
  }
  return -1;
}

std::string LinuxName(const HostPath& name) {
  Parsed parsed = Parse(name);
  if (parsed.is_sys) return "/" + parsed.full;
  if (parsed.rest == "etc/timezone") return "/etc/timezone";
  if (parsed.pid != 0) {
    std::string out = "/proc/" + std::to_string(parsed.pid);
    if (!parsed.rest.empty()) out += "/" + parsed.rest;
    return out;
  }
  return "/" + parsed.full;
}

unsigned long long Inode(const std::string& linux_path) {
  // Stable synthetic inode from the path.
  uint64_t hash = 1469598103934665603ULL;
  for (char c : linux_path) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ULL;
  }
  return hash & 0xFFFFFFFFFFFFULL;
}

NameStatus Describe(const HostPath& name) {
  Parsed parsed = Parse(name);
  FileSpec spec = DescribeFile(parsed);
  NameStatus status;
  status.type = spec.type;
  status.mode = spec.mode;
  status.fd = FdOfLink(name);
  if (parsed.rest.rfind("map_files/", 0) == 0) status.follow_error = EPERM;
  return status;
}

long long Time(const std::string& linux_path) {
  // FILETIME units (100 ns since 1601), per the shared interface.
  int64_t ns = BootTimeNs();
  if (linux_path.rfind("/proc/", 0) == 0) {
    const char* at = linux_path.c_str() + 6;
    char* end = nullptr;
    long pid = strtol(at, &end, 10);
    if (end != at && pid > 0) ns = ProcessStartNs(static_cast<pid_t>(pid));
    if (linux_path.rfind("/proc/self", 0) == 0) ns = ProcessStartNs(getpid());
  }
  constexpr int64_t kFiletimeEpochNs = 116444736000000000LL;
  return (ns + kFiletimeEpochNs) / 100;
}

bool DescribeHandle(gesher_handle file, unsigned* type, std::string* linux_path, unsigned* mode) {
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_virtual_fds.find(file);
  if (it == g_virtual_fds.end()) return false;
  if (type != nullptr) *type = it->second.type;
  if (linux_path != nullptr) *linux_path = it->second.linux_path;
  if (mode != nullptr) *mode = it->second.mode;
  return true;
}

bool DescribeTemporaryFile(gesher_handle file, unsigned* type, std::string* linux_path,
                           unsigned* mode) {
  return DescribeHandle(file, type, linux_path, mode);
}

}  // namespace procfs
}  // namespace gesher

// ------------------------------------------------------------ auxv providers

extern "C" {

const unsigned char* gesher_auxv_random(void) {
  static unsigned char random_bytes[16];
  static std::once_flag once;
  std::call_once(once, [] { arc4random_buf(random_bytes, sizeof(random_bytes)); });
  return random_bytes;
}

const char* gesher_auxv_platform(void) { return "aarch64"; }

uint64_t gesher_auxv_hwcap(void) {
  uint64_t caps = 0x1 | 0x2 | 0x4;  // FP, ASIMD, EVTSTRM
  auto flag = [](const char* name) {
    int64_t value = 0;
    size_t length = sizeof(value);
    return sysctlbyname(name, &value, &length, nullptr, 0) == 0 && value != 0;
  };
  if (flag("hw.optional.arm.FEAT_AES")) caps |= 1ULL << 3;
  if (flag("hw.optional.arm.FEAT_PMULL")) caps |= 1ULL << 4;
  if (flag("hw.optional.arm.FEAT_SHA1")) caps |= 1ULL << 5;
  if (flag("hw.optional.arm.FEAT_SHA256")) caps |= 1ULL << 6;
  if (flag("hw.optional.arm.FEAT_CRC32")) caps |= 1ULL << 7;
  if (flag("hw.optional.arm.FEAT_LSE")) caps |= 1ULL << 8;
  if (flag("hw.optional.arm.FEAT_FP16")) caps |= (1ULL << 9) | (1ULL << 10);
  if (flag("hw.optional.arm.FEAT_RDM")) caps |= 1ULL << 12;
  if (flag("hw.optional.arm.FEAT_JSCVT")) caps |= 1ULL << 13;
  if (flag("hw.optional.arm.FEAT_LRCPC")) caps |= 1ULL << 15;
  if (flag("hw.optional.arm.FEAT_DotProd")) caps |= 1ULL << 20;
  if (flag("hw.optional.arm.FEAT_SHA512")) caps |= 1ULL << 21;
  if (flag("hw.optional.arm.FEAT_SHA3")) caps |= 1ULL << 17;
  return caps;
}

uint64_t gesher_auxv_hwcap2(void) { return 0; }

const char* gesher_auxv_execfn(void) {
  static std::string path = [] {
    char buffer[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(getpid(), buffer, sizeof(buffer)) > 0) return std::string(buffer);
    return std::string("gesher");
  }();
  return path.c_str();
}

}  // extern "C"

namespace gesher {
namespace procfs {
void ProcfsForkLockImpl() { g_mutex.lock(); }
void ProcfsForkUnlockImpl() { g_mutex.unlock(); }
}  // namespace procfs
void ProcfsForkLock() { procfs::ProcfsForkLockImpl(); }
void ProcfsForkUnlock() { procfs::ProcfsForkUnlockImpl(); }
}  // namespace gesher
