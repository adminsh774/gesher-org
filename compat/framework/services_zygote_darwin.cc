// Gesher: processes of the Gesher device, the Darwin side (see services_zygote.h).
//
// The system server starts app processes itself (a zygote, lite: each is a
// new dalvikvm), and the first launcher starts binderd, servicemanager and
// the system server, detached: their own session, stdin from /dev/null,
// stdout and stderr appended to a log file, and no other descriptor of the
// starter's, so that a console closing or a pipe a test runner reads does
// not depend on them.
//
// The programs started here are host Mach-O binaries named by host paths, so
// they are managed with the host libc directly (resolved through RTLD_NEXT,
// as gesher-base does) rather than through gesher-base's guest path
// translation and guest exec. fork and waitpid are gesher-base's own: the
// fork set keeps the registries consistent across the fork, and waitpid
// reports Linux-encoded statuses, so exit codes decode the guest way
// (a SIGKILL death reads 137, as TerminateProcess(137) does on Windows).
//
// The kill-on-close job is a FIFO at $TMPDIR/gesher-job-<device>.fifo: the
// owner holds it open read/write and writes one byte; members (spawned with
// GESHER_JOB_FIFO naming it) and adopted processes (binderd, servicemanager,
// whose watchers derive the path from GESHER_BINDER) hold the read end, and
// a watcher thread (gesher_start_job_death_watch in gesher-base) ends the
// process when the FIFO reaches EOF after the byte. A breakaway spawn gets
// GESHER_JOB_FIFO empty, which disables the watcher; a spawn from a process
// with no job of its own leaves the variable unset, so the child stays
// adoptable and inherits any job this process belongs to.
#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "services_zygote.h"
#include "../posix/src/binder_wire.h"

namespace gesher {
namespace zygote {
namespace {

// --- host libc -------------------------------------------------------------
// Host errno values and flag constants that differ from the guest (Linux)
// ones in gesher-base's shadow headers. Only the values this file compares
// against or passes to host calls are spelled out.
constexpr int kHostEINTR = 4;
constexpr int kHostEIO = 5;
constexpr int kHostEAGAIN = 35;
constexpr int kHostEEXIST = 17;
constexpr int kHostECONNREFUSED = 61;
constexpr int kHostENXIO = 6;
constexpr int kHostENOENT = 2;
constexpr int kHostO_WRONLY = 0x0001;
constexpr int kHostO_RDWR = 0x0002;
constexpr int kHostO_NONBLOCK = 0x0004;
constexpr int kHostO_APPEND = 0x0008;
constexpr int kHostO_CREAT = 0x0200;
constexpr int kHostO_CLOEXEC = 0x1000000;
constexpr int kHostF_GETFD = 1;
constexpr int kHostF_SETFD = 2;
constexpr int kHostF_DUPFD = 0;
constexpr int kHostFD_CLOEXEC = 1;
constexpr int kHostLOCK_EX = 2;
constexpr int kHostLOCK_NB = 4;
constexpr int kHostLOCK_UN = 8;
constexpr int kHostPOLLIN = 0x0001;
constexpr int kHostSIGKILL = 9;
constexpr int kHostSIG_SETMASK = 3;
constexpr int kHostRLIMIT_AS = 5;
constexpr int kHostPRIO_PROCESS = 0;
constexpr int kHostAF_UNIX = 1;
constexpr int kHostSOCK_STREAM = 1;
constexpr int kHostSOL_LOCAL = 0;
constexpr int kHostLOCAL_PEERPID = 0x002;
constexpr int kHostX_OK = 1;

template <typename Fn>
Fn Host(const char* name) {
  return reinterpret_cast<Fn>(dlsym(RTLD_NEXT, name));
}

int HostErrno() {
  using Fn = int* (*)();
  static Fn fn = Host<Fn>("__error");
  return fn != nullptr ? *fn() : 0;
}

void SetHostErrno(int error) {
  using Fn = int* (*)();
  static Fn fn = Host<Fn>("__error");
  if (fn != nullptr) *fn() = error;
}

struct HostPollFd {
  int fd;
  short events;
  short revents;
};

struct HostRlimit {
  uint64_t cur;
  uint64_t max;
};

// The host functions the fork child uses, resolved before the fork so the
// child only calls async-signal-safe operations on plain pointers.
struct ChildHost {
  int (*setsid)() = nullptr;
  int (*dup2)(int, int) = nullptr;
  int (*close)(int) = nullptr;
  int (*execve)(const char*, char* const*, char* const*) = nullptr;
  long (*write)(int, const void*, size_t) = nullptr;
  void (*_exit)(int) = nullptr;
  int (*setrlimit)(int, const HostRlimit*) = nullptr;
  int (*setpriority)(int, int, int) = nullptr;
  int (*pthread_sigmask)(int, const uint32_t*, uint32_t*) = nullptr;
  int* (*__error)() = nullptr;
};

ChildHost ResolveChildHost() {
  ChildHost h;
  h.setsid = Host<int (*)()>("setsid");
  h.dup2 = Host<int (*)(int, int)>("dup2");
  h.close = Host<int (*)(int)>("close");
  h.execve = Host<int (*)(const char*, char* const*, char* const*)>("execve");
  h.write = Host<long (*)(int, const void*, size_t)>("write");
  h._exit = Host<void (*)(int)>("_exit");
  h.setrlimit = Host<int (*)(int, const HostRlimit*)>("setrlimit");
  h.setpriority = Host<int (*)(int, int, int)>("setpriority");
  h.pthread_sigmask = Host<int (*)(int, const uint32_t*, uint32_t*)>("pthread_sigmask");
  h.__error = Host<int* (*)()>("__error");
  return h;
}

int HostOpen(const char* path, int flags, int mode) {
  using Fn = int (*)(const char*, int, ...);
  static Fn fn = Host<Fn>("open");
  return fn(path, flags, mode);
}

int HostClose(int fd) {
  using Fn = int (*)(int);
  static Fn fn = Host<Fn>("close");
  return fn(fd);
}

long HostRead(int fd, void* buffer, size_t count) {
  using Fn = long (*)(int, void*, size_t);
  static Fn fn = Host<Fn>("read");
  return fn(fd, buffer, count);
}

long HostWrite(int fd, const void* buffer, size_t count) {
  using Fn = long (*)(int, const void*, size_t);
  static Fn fn = Host<Fn>("write");
  return fn(fd, buffer, count);
}

int HostPipe(int fds[2]) {
  using Fn = int (*)(int[2]);
  static Fn fn = Host<Fn>("pipe");
  return fn(fds);
}

int HostFcntl(int fd, int command, int argument) {
  using Fn = int (*)(int, int, ...);
  static Fn fn = Host<Fn>("fcntl");
  return fn(fd, command, argument);
}

bool SetCloexec(int fd) {
  int flags = HostFcntl(fd, kHostF_GETFD, 0);
  return flags >= 0 && HostFcntl(fd, kHostF_SETFD, flags | kHostFD_CLOEXEC) == 0;
}

int HostKill(int pid, int sig) {
  using Fn = int (*)(int, int);
  static Fn fn = Host<Fn>("kill");
  return fn(pid, sig);
}

int HostPoll(HostPollFd* fds, unsigned long count, int timeout_ms) {
  using Fn = int (*)(HostPollFd*, unsigned long, int);
  static Fn fn = Host<Fn>("poll");
  return fn(fds, count, timeout_ms);
}

void SleepMs(int ms) {
  using Fn = int (*)(useconds_t);
  static Fn fn = Host<Fn>("usleep");
  if (fn != nullptr) fn(static_cast<useconds_t>(ms) * 1000);
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// --- UTF-16 <-> UTF-8 --------------------------------------------------------
// Unpaired surrogates and invalid sequences become U+FFFD: the strings come
// from Java and name host paths and arguments, where a replacement character
// fails the operation cleanly instead of crashing it.

std::string ToUtf8(const std::u16string& text) {
  std::string out;
  for (size_t i = 0; i < text.size(); i++) {
    uint32_t cp = text[i];
    if (cp >= 0xd800 && cp <= 0xdbff) {
      if (i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff) {
        cp = 0x10000 + ((cp - 0xd800) << 10) + (text[i + 1] - 0xdc00);
        i++;
      } else {
        cp = 0xfffd;
      }
    } else if (cp >= 0xdc00 && cp <= 0xdfff) {
      cp = 0xfffd;
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
      out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
  }
  return out;
}

std::u16string ToUtf16(const std::string& text) {
  std::u16string out;
  size_t i = 0;
  while (i < text.size()) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    uint32_t cp;
    size_t length;
    if (c < 0x80) {
      cp = c;
      length = 1;
    } else if ((c & 0xe0) == 0xc0) {
      cp = c & 0x1f;
      length = 2;
    } else if ((c & 0xf0) == 0xe0) {
      cp = c & 0x0f;
      length = 3;
    } else if ((c & 0xf8) == 0xf0) {
      cp = c & 0x07;
      length = 4;
    } else {
      cp = 0xfffd;
      length = 1;
    }
    if (length > 1) {
      if (i + length > text.size()) {
        cp = 0xfffd;
        length = 1;
      } else {
        for (size_t j = 1; j < length; j++) {
          unsigned char next = static_cast<unsigned char>(text[i + j]);
          if ((next & 0xc0) != 0x80) {
            cp = 0xfffd;
            length = 1;
            break;
          }
          cp = (cp << 6) | (next & 0x3f);
        }
      }
    }
    i += length;
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
    if (cp < 0x10000) {
      out.push_back(static_cast<char16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xd800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xdc00 + (cp & 0x3ff)));
    }
  }
  return out;
}

// --- command lines -----------------------------------------------------------
// The tokenizer is CommandLineToArgvW's, matching the Java side's
// VmCommandLine reader token for token (including "" inside quotes reading
// as a literal quote), so a command line Java built or read back parses the
// same here.

bool IsSpace(char16_t c) { return c == u' ' || c == u'\t'; }

std::vector<std::u16string> TokenizeCommandLine(const std::u16string& command) {
  std::vector<std::u16string> tokens;
  size_t at = 0;
  const size_t length = command.size();
  while (at < length) {
    while (at < length && IsSpace(command[at])) at++;
    if (at == length) break;
    std::u16string token;
    bool quoted = false;
    while (at < length && (quoted || !IsSpace(command[at]))) {
      size_t slashes = 0;
      while (at < length && command[at] == u'\\') {
        slashes++;
        at++;
      }
      if (at < length && command[at] == u'"') {
        token.append(slashes / 2, u'\\');
        if ((slashes & 1) != 0) {
          token.push_back(u'"');
        } else if (quoted && at + 1 < length && command[at + 1] == u'"') {
          token.push_back(u'"');
          at++;
        } else {
          quoted = !quoted;
        }
        at++;
      } else {
        token.append(slashes, u'\\');
        if (at < length && (quoted || !IsSpace(command[at]))) token.push_back(command[at++]);
      }
    }
    tokens.push_back(std::move(token));
  }
  return tokens;
}

// Zygote.quote's rule, so CommandLine() round-trips through the tokenizer.
std::u16string QuoteArg(const std::u16string& arg) {
  if (!arg.empty() && arg.find(u' ') == std::u16string::npos &&
      arg.find(u'\t') == std::u16string::npos && arg.find(u'"') == std::u16string::npos) {
    return arg;
  }
  std::u16string out = u"\"";
  size_t backslashes = 0;
  for (char16_t c : arg) {
    if (c == u'\\') {
      backslashes++;
      continue;
    }
    if (c == u'"') backslashes = backslashes * 2 + 1;
    out.append(backslashes, u'\\');
    backslashes = 0;
    out.push_back(c);
  }
  out.append(backslashes * 2, u'\\');
  out.push_back(u'"');
  return out;
}

// --- host environment --------------------------------------------------------

std::vector<std::string> HostEnvironment() {
  std::vector<std::string> entries;
  char** host_env = *_NSGetEnviron();
  if (host_env == nullptr) return entries;
  for (char** p = host_env; *p != nullptr; p++) entries.emplace_back(*p);
  return entries;
}

std::string HostEnvValue(const std::vector<std::string>& entries, const char* name) {
  const size_t length = strlen(name);
  for (const std::string& entry : entries) {
    if (entry.size() > length && entry.compare(0, length, name) == 0 && entry[length] == '=') {
      return entry.substr(length + 1);
    }
  }
  return {};
}

// This process's host environment with `set` applied and `unset` removed.
// Names match exactly (Darwin environment names are case-sensitive, unlike
// Windows').
std::vector<std::string> EnvironmentEntries(const std::vector<std::u16string>& set,
                                            const std::vector<std::u16string>& unset) {
  std::vector<std::string> entries = HostEnvironment();
  auto name_of = [](const std::string& entry) {
    return entry.substr(0, entry.find('='));
  };
  auto drop = [&entries, &name_of](const std::string& name) {
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const std::string& e) { return name_of(e) == name; }),
                  entries.end());
  };
  for (const std::u16string& name : unset) drop(ToUtf8(name));
  for (const std::u16string& assignment : set) {
    std::string utf8 = ToUtf8(assignment);
    drop(name_of(utf8));
    entries.push_back(std::move(utf8));
  }
  return entries;
}

std::string TmpDir() {
  std::string tmp = HostEnvValue(HostEnvironment(), "TMPDIR");
  return tmp.empty() ? "/tmp" : tmp;
}

bool MakeDirectory(const std::string& path) {
  using Fn = int (*)(const char*, int);
  static Fn fn = Host<Fn>("mkdir");
  return fn(path.c_str(), 0700) == 0 || HostErrno() == kHostEEXIST;
}

// A name safe as one path component under a gesher-owned directory.
std::string SanitizeName(const std::u16string& name) {
  std::string utf8 = ToUtf8(name);
  for (char& c : utf8) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-';
    if (!ok) c = '_';
  }
  if (utf8.empty() || utf8 == "." || utf8 == "..") utf8 = "_";
  return utf8;
}

// --- process identity --------------------------------------------------------
// A process's creation time as microseconds since the epoch, from
// proc_pidinfo: the identity ChildStartTime, KillChild and WaitChild pin,
// as the FILETIME does on Windows.

struct HostProcBsdInfo {
  uint32_t pbi_flags;
  uint32_t pbi_status;
  uint32_t pbi_xstatus;
  uint32_t pbi_pid;
  uint32_t pbi_ppid;
  uint32_t pbi_uid;
  uint32_t pbi_gid;
  uint32_t pbi_ruid;
  uint32_t pbi_rgid;
  uint32_t pbi_svuid;
  uint32_t pbi_svgid;
  uint32_t rfu_1;
  char pbi_comm[17];  // MAXCOMLEN + 1
  char pbi_name[33];  // 2 * MAXCOMLEN + 1
  uint32_t pbi_nfiles;
  uint32_t pbi_pgid;
  uint32_t pbi_pjobc;
  uint32_t e_tdev;
  uint32_t e_tpgid;
  int32_t pbi_nice;
  uint64_t pbi_start_tvsec;
  uint64_t pbi_start_tvusec;
};

constexpr int kHostProcPidTbsdInfo = 3;
constexpr uint32_t kHostSzomb = 5;

// The raw creation time (a zombie keeps its start time), or 0.
int64_t ProcessStartTimeRaw(int pid) {
  using Fn = int (*)(int, int, uint64_t, void*, int);
  static Fn fn = Host<Fn>("proc_pidinfo");
  if (fn == nullptr || pid <= 0) return 0;
  HostProcBsdInfo info{};
  if (fn(pid, kHostProcPidTbsdInfo, 0, &info, static_cast<int>(sizeof(info))) !=
      static_cast<int>(sizeof(info))) {
    return 0;
  }
  return static_cast<int64_t>(info.pbi_start_tvsec) * 1000000 +
         static_cast<int64_t>(info.pbi_start_tvusec);
}

bool ProcessIsZombie(int pid) {
  using Fn = int (*)(int, int, uint64_t, void*, int);
  static Fn fn = Host<Fn>("proc_pidinfo");
  if (fn == nullptr || pid <= 0) return false;
  HostProcBsdInfo info{};
  return fn(pid, kHostProcPidTbsdInfo, 0, &info, static_cast<int>(sizeof(info))) ==
             static_cast<int>(sizeof(info)) &&
         info.pbi_status == kHostSzomb;
}

// --- the children this process started ---------------------------------------

struct Child {
  int64_t start_time = 0;
  bool exited = false;
  int code = 0;  // exit code, or 128 + the Linux signal that killed it
  int waiters = 0;
  bool exitcode_consumed = false;
  bool waitchild_done = false;
  bool job_member = false;
};

std::mutex g_lock;
std::map<int, Child> g_children;
int g_job_fd = -1;        // this process's job FIFO, held open read/write
std::string g_job_path;   // its path, named to members as GESHER_JOB_FIFO

int DecodeWaitStatus(int status) {
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return -1;
}

// Reaps the child if it has exited. Called with g_lock held.
void ReapCheck(int pid, Child* child) {
  if (child->exited) return;
  int status = 0;
  pid_t result = waitpid(pid, &status, WNOHANG);
  if (result > 0) {
    child->exited = true;
    child->code = DecodeWaitStatus(status);
  } else if (result < 0 && errno == ECHILD) {
    // Reaped elsewhere (a guest waitpid(-1) in this process): the exit code
    // is unknowable now; report the failure as ExitCode does for a process
    // this one does not know.
    child->exited = true;
    child->code = -1;
  }
}

// Drops the record once nobody can still ask for it: ExitCode consumed the
// code (or WaitChild returned it) and no WaitChild is in flight.
void MaybeErase(int pid, const Child& child) {
  if (child.exited && child.waiters == 0 && (child.exitcode_consumed || child.waitchild_done)) {
    g_children.erase(pid);
  }
}

std::string JobFifoPath() {
  std::string device = HostEnvValue(HostEnvironment(), "GESHER_BINDER");
  std::string name = "gesher-job-" + (device.empty() ? std::string("default") : device) + ".fifo";
  return TmpDir() + "/" + name;
}

// Creates this process's job FIFO and writes the byte members wait for
// before EOF means the owner died. Called with g_lock held.
bool EnsureJob() {
  if (g_job_fd >= 0) return true;
  using MkfifoFn = int (*)(const char*, int);
  using UnlinkFn = int (*)(const char*);
  static MkfifoFn mkfifo_fn = Host<MkfifoFn>("mkfifo");
  static UnlinkFn unlink_fn = Host<UnlinkFn>("unlink");
  if (mkfifo_fn == nullptr || unlink_fn == nullptr) return false;
  std::string path = JobFifoPath();
  unlink_fn(path.c_str());  // a previous owner's FIFO; its members saw EOF
  if (mkfifo_fn(path.c_str(), 0600) != 0) return false;
  // Read/write: never blocks, and holds a write end, so members' reads reach
  // EOF exactly when this process ends. CLOEXEC keeps the write end out of
  // children, which open the FIFO by path instead.
  int fd = HostOpen(path.c_str(), kHostO_RDWR | kHostO_CLOEXEC, 0);
  if (fd < 0) return false;
  char byte = 1;
  if (HostWrite(fd, &byte, 1) != 1) {
    HostClose(fd);
    return false;
  }
  g_job_fd = fd;
  g_job_path = path;
  return true;
}

// The open descriptors above stderr, for the fork child to close. Read in
// the parent (opendir is not async-signal-safe); a descriptor another
// thread opens between here and the fork can still leak, which the Windows
// handle list also cannot fully prevent across threads.
std::vector<int> OpenFdsAboveStderr() {
  std::vector<int> fds;
  using OpendirFn = void* (*)(const char*);
  using ReaddirFn = void* (*)(void*);
  using ClosedirFn = int (*)(void*);
  static OpendirFn opendir_fn = Host<OpendirFn>("opendir");
  static ReaddirFn readdir_fn = Host<ReaddirFn>("readdir");
  static ClosedirFn closedir_fn = Host<ClosedirFn>("closedir");
  if (opendir_fn == nullptr || readdir_fn == nullptr || closedir_fn == nullptr) return fds;
  void* dir = opendir_fn("/dev/fd");
  if (dir == nullptr) return fds;
  // Darwin's struct dirent: d_ino, d_seekoff, d_reclen, d_namlen, d_type, d_name.
  struct HostDirent {
    uint64_t d_ino;
    uint64_t d_seekoff;
    uint16_t d_reclen;
    uint16_t d_namlen;
    uint8_t d_type;
    char d_name[1024];
  };
  while (void* entry = readdir_fn(dir)) {
    const auto* dirent = static_cast<const HostDirent*>(entry);
    char* end = nullptr;
    long fd = strtol(dirent->d_name, &end, 10);
    if (end != dirent->d_name && *end == '\0' && fd > 2) fds.push_back(static_cast<int>(fd));
  }
  closedir_fn(dir);
  return fds;
}

std::string ExeDir(const std::string& exe_path) {
  size_t slash = exe_path.rfind('/');
  return slash == std::string::npos ? std::string() : exe_path.substr(0, slash);
}

// The program a command line names: the token itself when it carries a path,
// else the executable's directory and then PATH, as CreateProcessW searches.
std::string ResolveProgram(const std::string& program, const std::string& exe_dir,
                           const std::string& path_env) {
  using Fn = int (*)(const char*, int);
  static Fn access_fn = Host<Fn>("access");
  auto usable = [](const std::string& candidate) {
    return access_fn != nullptr && access_fn(candidate.c_str(), kHostX_OK) == 0;
  };
  if (program.find('/') != std::string::npos) return usable(program) ? program : std::string();
  if (!exe_dir.empty()) {
    std::string candidate = exe_dir + "/" + program;
    if (usable(candidate)) return candidate;
  }
  size_t at = 0;
  while (at <= path_env.size()) {
    size_t colon = path_env.find(':', at);
    std::string dir = path_env.substr(at, colon == std::string::npos ? colon : colon - at);
    std::string candidate = dir.empty() ? program : dir + "/" + program;
    if (usable(candidate)) return candidate;
    if (colon == std::string::npos) break;
    at = colon + 1;
  }
  return {};
}

struct SpawnPlan {
  std::string program;
  std::vector<std::string> argv;
  std::vector<std::string> env;
  std::vector<int> close_fds;
  int stdin_fd = -1;
  int stdout_fd = -1;  // -1: inherit (RestartWithUid)
  int stderr_fd = -2;  // -2: same as stdout_fd; -1: inherit
  bool compiler = false;
  uint32_t compiler_memory_mib = 0;
};

// Runs the plan in a fork child and reports the exec outcome. Returns the
// pid, or -(host errno) when the child could not exec.
int ForkExec(const SpawnPlan& plan) {
  // Everything the child touches is prepared here, before the fork.
  std::vector<char*> argv;
  argv.reserve(plan.argv.size() + 1);
  for (const std::string& arg : plan.argv) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);
  std::vector<char*> envp;
  envp.reserve(plan.env.size() + 1);
  for (const std::string& entry : plan.env) envp.push_back(const_cast<char*>(entry.c_str()));
  envp.push_back(nullptr);
  const ChildHost host = ResolveChildHost();
  if (host.execve == nullptr || host._exit == nullptr) return -ENOSYS;

  int error_pipe[2];
  if (HostPipe(error_pipe) != 0) return -HostErrno();
  // The child's dup2s must not clobber the pipe: keep both ends above stderr.
  for (int& fd : error_pipe) {
    if (fd <= 2) {
      int moved = HostFcntl(fd, kHostF_DUPFD, 3);
      if (moved < 0) {
        int error = HostErrno();
        HostClose(error_pipe[0]);
        HostClose(error_pipe[1]);
        return -error;
      }
      HostClose(fd);
      fd = moved;
    }
  }
  if (!SetCloexec(error_pipe[0]) || !SetCloexec(error_pipe[1])) {
    int error = HostErrno();
    HostClose(error_pipe[0]);
    HostClose(error_pipe[1]);
    return -error;
  }
  const int error_write = error_pipe[1];

  pid_t pid = fork();
  if (pid < 0) {
    int error = errno;
    HostClose(error_pipe[0]);
    HostClose(error_pipe[1]);
    return -error;
  }
  if (pid == 0) {
    // The child: async-signal-safe calls only, on pointers resolved above.
    auto fail = [&]() {
      int error = host.__error != nullptr ? *host.__error() : 0;
      if (error == 0) error = 1;
      host.write(error_write, &error, sizeof(error));
      host._exit(127);
    };
    if (host.setsid() < 0) fail();
    if (plan.stdin_fd >= 0 && host.dup2(plan.stdin_fd, 0) < 0) fail();
    if (plan.stdout_fd >= 0 && host.dup2(plan.stdout_fd, 1) < 0) fail();
    const int stderr_source = plan.stderr_fd == -2 ? plan.stdout_fd : plan.stderr_fd;
    if (stderr_source >= 0 && host.dup2(stderr_source, 2) < 0) fail();
    host.close(error_pipe[0]);
    for (int fd : plan.close_fds) {
      if (fd != error_write) host.close(fd);
    }
    if (plan.compiler) {
      // Best-effort compiler budgets: an address-space cap and a below-normal
      // priority. Darwin has no per-process CPU-rate cap or memory priority;
      // the one-process limit is not enforceable either (dex2oat does not
      // fork in practice).
      HostRlimit limit{static_cast<uint64_t>(plan.compiler_memory_mib) * 1024 * 1024,
                       static_cast<uint64_t>(plan.compiler_memory_mib) * 1024 * 1024};
      host.setrlimit(kHostRLIMIT_AS, &limit);
      host.setpriority(kHostPRIO_PROCESS, 0, 10);
    }
    uint32_t empty_mask = 0;
    host.pthread_sigmask(kHostSIG_SETMASK, &empty_mask, nullptr);
    host.execve(plan.program.c_str(), argv.data(), envp.data());
    fail();
  }
  HostClose(error_pipe[1]);
  int child_error = 0;
  size_t got = 0;
  bool read_failed = false;
  int read_errno = 0;
  while (got < sizeof(child_error)) {
    long n = HostRead(error_pipe[0], reinterpret_cast<char*>(&child_error) + got,
                      sizeof(child_error) - got);
    if (n > 0) {
      got += static_cast<size_t>(n);
    } else if (n == 0) {
      break;  // EOF: the exec closed the pipe
    } else if (HostErrno() != kHostEINTR) {
      read_failed = true;
      read_errno = HostErrno();
      break;
    }
  }
  HostClose(error_pipe[0]);
  if (got == sizeof(child_error)) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return -child_error;
  }
  if (read_failed || got > 0) {
    // The error pipe broke mid-report (or after a partial errno): the exec
    // state is unknown, so do not report a child we cannot vouch for.
    HostKill(pid, kHostSIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return -(read_errno != 0 ? read_errno : kHostEIO);
  }
  return static_cast<int>(pid);
}

// Moves a descriptor above stderr so the child's dup2s cannot clobber it.
int AboveStderr(int fd) {
  if (fd > 2) return fd;
  int moved = HostFcntl(fd, kHostF_DUPFD, 3);
  const int error = HostErrno();
  HostClose(fd);  // consumed either way; callers treat -1 as "no fd"
  if (moved < 0) {
    SetHostErrno(error);
    return -1;
  }
  return moved;
}

// --- AppContainer folders ------------------------------------------------------
// Darwin has no per-app token: an app process runs as the user, and what it
// may reach is governed by gesher-base's storage policy. The container is
// its folder (TEMP/TMP point into it, as on Windows); the grant functions
// have nothing to grant and answer success once the name is well-formed.

bool ValidContainerName(const std::u16string& name) {
  if (name.empty() || name.size() > 64) return false;
  for (char16_t c : name) {
    const bool ok = (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') ||
                    (c >= u'0' && c <= u'9') || c == u'.' || c == u'-';
    if (!ok) return false;
  }
  return name != u"." && name != u"..";
}

std::string AppContainerFolder(const std::u16string& name) {
  return TmpDir() + "/gesher-appcontainer/" + ToUtf8(name);
}

bool RemoveTree(const std::string& path) {
  using OpendirFn = void* (*)(const char*);
  using ReaddirFn = void* (*)(void*);
  using ClosedirFn = int (*)(void*);
  using UnlinkFn = int (*)(const char*);
  using RmdirFn = int (*)(const char*);
  static OpendirFn opendir_fn = Host<OpendirFn>("opendir");
  static ReaddirFn readdir_fn = Host<ReaddirFn>("readdir");
  static ClosedirFn closedir_fn = Host<ClosedirFn>("closedir");
  static UnlinkFn unlink_fn = Host<UnlinkFn>("unlink");
  static RmdirFn rmdir_fn = Host<RmdirFn>("rmdir");
  if (opendir_fn == nullptr || readdir_fn == nullptr || closedir_fn == nullptr ||
      unlink_fn == nullptr || rmdir_fn == nullptr) {
    return false;
  }
  void* dir = opendir_fn(path.c_str());
  if (dir == nullptr) return HostErrno() == kHostENOENT;
  struct HostDirent {
    uint64_t d_ino;
    uint64_t d_seekoff;
    uint16_t d_reclen;
    uint16_t d_namlen;
    uint8_t d_type;
    char d_name[1024];
  };
  constexpr uint8_t kDtDir = 4;
  bool ok = true;
  while (void* entry = readdir_fn(dir)) {
    const auto* dirent = static_cast<const HostDirent*>(entry);
    std::string name(dirent->d_name, dirent->d_namlen);
    if (name == "." || name == "..") continue;
    std::string child = path + "/" + name;
    // Symlinks are unlinked, never followed (d_type says so; DT_UNKNOWN
    // falls back to unlink, which is also right for a symlink).
    if (dirent->d_type == kDtDir) {
      ok = RemoveTree(child) && ok;
    } else if (unlink_fn(child.c_str()) != 0 && HostErrno() != kHostENOENT) {
      ok = false;
    }
  }
  closedir_fn(dir);
  return rmdir_fn(path.c_str()) == 0 && ok;
}

int SpawnImpl(const std::u16string& command_line, std::vector<std::u16string> set,
              const std::vector<std::u16string>& unset, const std::u16string& log_path,
              bool breakaway, uint32_t compiler_memory_mib, uint32_t compiler_cpu_rate,
              const AppContainerSpec* sandbox) {
  const bool compiler = compiler_memory_mib != 0;
  if (compiler && (breakaway || compiler_memory_mib < 512 || compiler_memory_mib > 2048 ||
                   compiler_cpu_rate < 100 || compiler_cpu_rate > 10000)) {
    return -EINVAL;
  }
  if (sandbox != nullptr) {
    uint32_t error = EnsureAppContainer(sandbox->name, sandbox->display_name);
    if (error != 0) return -static_cast<int>(error);
    // Temporary files in the container's own folder.
    std::u16string folder = ToUtf16(AppContainerFolder(sandbox->name));
    set.push_back(u"TEMP=" + folder);
    set.push_back(u"TMP=" + folder);
  }
  std::vector<std::u16string> tokens = TokenizeCommandLine(command_line);
  if (tokens.empty()) return -EINVAL;

  SpawnPlan plan;
  plan.compiler = compiler;
  plan.compiler_memory_mib = compiler_memory_mib;
  for (const std::u16string& token : tokens) plan.argv.push_back(ToUtf8(token));
  plan.env = EnvironmentEntries(set, unset);
  {
    std::string exe_dir = ExeDir(ToUtf8(ExePath()));
    std::string path_env = HostEnvValue(HostEnvironment(), "PATH");
    plan.program = ResolveProgram(plan.argv[0], exe_dir, path_env);
    if (plan.program.empty()) return -ENOENT;
  }

  int log = HostOpen(ToUtf8(log_path).c_str(), kHostO_WRONLY | kHostO_CREAT | kHostO_APPEND, 0644);
  if (log < 0) return -HostErrno();
  log = AboveStderr(log);
  if (log < 0) return -HostErrno();
  int nul = HostOpen("/dev/null", 0, 0);
  if (nul < 0) {
    int error = HostErrno();
    HostClose(log);
    return -error;
  }
  nul = AboveStderr(nul);
  if (nul < 0) {
    int error = HostErrno();
    HostClose(log);
    return -error;
  }
  plan.stdin_fd = nul;
  plan.stdout_fd = log;

  // Job membership rides the environment: our own job's FIFO when we own
  // one, the inherited one when we belong to a job, and an explicit empty
  // value on breakaway so the child escapes both.
  bool job_member = false;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    auto set_job_env = [&plan](const std::string& value) {
      plan.env.erase(std::remove_if(plan.env.begin(), plan.env.end(),
                                    [](const std::string& e) {
                                      return e.rfind("GESHER_JOB_FIFO=", 0) == 0;
                                    }),
                     plan.env.end());
      plan.env.push_back("GESHER_JOB_FIFO=" + value);
    };
    if (breakaway) {
      // Escape the job this spawn would otherwise join. With no job in
      // sight, leave the variable unset: the child stays adoptable (the
      // launcher's binderd and servicemanager are adopted this way).
      if (g_job_fd >= 0 || !HostEnvValue(plan.env, "GESHER_JOB_FIFO").empty()) set_job_env("");
    } else if (g_job_fd >= 0) {
      set_job_env(g_job_path);
      job_member = true;
    } else {
      job_member = !HostEnvValue(plan.env, "GESHER_JOB_FIFO").empty();
    }
  }
  plan.close_fds = OpenFdsAboveStderr();

  int pid = ForkExec(plan);
  HostClose(log);
  HostClose(nul);
  if (pid < 0) return pid;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    Child child;
    child.start_time = ProcessStartTimeRaw(pid);
    child.job_member = job_member;
    g_children[pid] = child;
  }
  return pid;
}

}  // namespace

int Spawn(const std::u16string& command_line, const std::vector<std::u16string>& set,
          const std::vector<std::u16string>& unset, const std::u16string& log_path,
          bool breakaway, uint32_t compiler_memory_mib, uint32_t compiler_cpu_rate) {
  return SpawnImpl(command_line, set, unset, log_path, breakaway, compiler_memory_mib,
                   compiler_cpu_rate, nullptr);
}

int SpawnInAppContainer(const std::u16string& command_line,
                        const std::vector<std::u16string>& set,
                        const std::vector<std::u16string>& unset, const std::u16string& log_path,
                        const AppContainerSpec& sandbox) {
  return SpawnImpl(command_line, set, unset, log_path, false, 0, 0, &sandbox);
}

uint32_t EnsureAppContainer(const std::u16string& name, const std::u16string& /*display_name*/) {
  if (!ValidContainerName(name)) return EINVAL;
  if (!MakeDirectory(TmpDir() + "/gesher-appcontainer")) return HostErrno();
  if (!MakeDirectory(AppContainerFolder(name))) return HostErrno();
  return 0;
}

uint32_t GrantToAppContainer(const std::u16string& /*path*/, const std::u16string& name,
                             uint32_t /*access*/, bool /*inherit*/) {
  return ValidContainerName(name) ? 0 : EINVAL;
}

uint32_t RevokeFromAppContainer(const std::u16string& /*path*/, const std::u16string& name) {
  return ValidContainerName(name) ? 0 : EINVAL;
}

uint32_t SetAppContainerStorageAccess(const std::u16string& /*path*/, const std::u16string& name,
                                      uint32_t /*access*/, bool /*inherit*/) {
  return ValidContainerName(name) ? 0 : EINVAL;
}

uint32_t ProtectPrivateStorage(const std::u16string& path) {
  using Fn = int (*)(const char*, int);
  static Fn fn = Host<Fn>("chmod");
  if (fn == nullptr) return ENOSYS;
  return fn(ToUtf8(path).c_str(), 0700) == 0 ? 0 : static_cast<uint32_t>(HostErrno());
}

uint32_t GrantToCapability(const std::u16string& /*path*/, const std::u16string& /*capability*/,
                           uint32_t /*access*/, bool /*inherit*/) {
  return 0;
}

uint32_t DeleteAppContainer(const std::u16string& name) {
  if (!ValidContainerName(name)) return EINVAL;
  std::string folder = AppContainerFolder(name);
  if (RemoveTree(folder)) return 0;
  int error = HostErrno();
  return error == kHostENOENT ? 0 : static_cast<uint32_t>(error);
}

uint32_t RestartWithUid(int uid, uint32_t* exit_code) {
  if (uid < 10000 || exit_code == nullptr) return EINVAL;
  std::string exe = ToUtf8(ExePath());
  if (exe.empty()) return EINVAL;
  // This is a loop guard, never evidence of package admission. The new VM parses
  // and admits the APK again and checks its native/Binder UID before binding it.
  const std::string identity = std::to_string(uid);

  SpawnPlan plan;
  plan.program = exe;
  const int argc = *_NSGetArgc();
  char** argv = *_NSGetArgv();
  for (int i = 0; i < argc; i++) plan.argv.emplace_back(argv[i]);
  if (plan.argv.empty()) plan.argv.push_back(exe);
  plan.env = EnvironmentEntries(
      {ToUtf16("GESHER_UID=" + identity), ToUtf16("GESHER_BINDER_UID=" + identity),
       u"GESHER_STANDALONE_RESTARTED=1"},
      {});

  // A fresh job FIFO this process holds while it waits: if this process
  // ends first, the child ends with it.
  using MkfifoFn = int (*)(const char*, int);
  using UnlinkFn = int (*)(const char*);
  static MkfifoFn mkfifo_fn = Host<MkfifoFn>("mkfifo");
  static UnlinkFn unlink_fn = Host<UnlinkFn>("unlink");
  if (mkfifo_fn == nullptr || unlink_fn == nullptr) return ENOSYS;
  std::string job_path = TmpDir() + "/gesher-job-restart-" + std::to_string(getpid()) + ".fifo";
  unlink_fn(job_path.c_str());
  if (mkfifo_fn(job_path.c_str(), 0600) != 0) return static_cast<uint32_t>(HostErrno());
  int job_fd = HostOpen(job_path.c_str(), kHostO_RDWR | kHostO_CLOEXEC, 0);
  if (job_fd < 0) {
    int error = HostErrno();
    unlink_fn(job_path.c_str());
    return static_cast<uint32_t>(error);
  }
  char byte = 1;
  if (HostWrite(job_fd, &byte, 1) != 1) {
    int error = HostErrno();
    HostClose(job_fd);
    unlink_fn(job_path.c_str());
    return static_cast<uint32_t>(error);
  }
  plan.env.push_back("GESHER_JOB_FIFO=" + job_path);
  plan.close_fds = OpenFdsAboveStderr();
  // Standard handles are inherited as they are; a missing one gets /dev/null,
  // as on Windows.
  int nul = -1;
  for (int fd = 0; fd < 3; fd++) {
    if (HostFcntl(fd, kHostF_GETFD, 0) < 0) {
      if (nul < 0) {
        nul = HostOpen("/dev/null", kHostO_RDWR, 0);
        if (nul < 0) {
          int error = HostErrno();
          HostClose(job_fd);
          unlink_fn(job_path.c_str());
          return static_cast<uint32_t>(error);
        }
        nul = AboveStderr(nul);
      }
      if (fd == 0) plan.stdin_fd = nul;
      if (fd == 1) plan.stdout_fd = nul;
      if (fd == 2) plan.stderr_fd = nul;
    }
  }

  int pid = ForkExec(plan);
  if (nul >= 0) HostClose(nul);
  if (pid < 0) {
    HostClose(job_fd);
    unlink_fn(job_path.c_str());
    return static_cast<uint32_t>(-pid);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      int error = errno;
      HostClose(job_fd);
      unlink_fn(job_path.c_str());
      return static_cast<uint32_t>(error);
    }
  }
  HostClose(job_fd);
  unlink_fn(job_path.c_str());
  *exit_code = static_cast<uint32_t>(DecodeWaitStatus(status));
  return 0;
}

int64_t StartTime(int pid) {
  if (pid <= 0) return 0;
  if (ProcessIsZombie(pid)) return 0;
  return ProcessStartTimeRaw(pid);
}

int64_t ChildStartTime(int pid) {
  std::lock_guard<std::mutex> guard(g_lock);
  auto it = g_children.find(pid);
  return it == g_children.end() ? 0 : it->second.start_time;
}

int ExitCode(int pid) {
  std::lock_guard<std::mutex> guard(g_lock);
  auto it = g_children.find(pid);
  if (it == g_children.end()) return -1;
  ReapCheck(pid, &it->second);
  if (!it->second.exited) return 259;  // STILL_ACTIVE
  int code = it->second.code;
  it->second.exitcode_consumed = true;
  MaybeErase(pid, it->second);
  return code;
}

bool KillChild(int pid, int64_t start_time) {
  if (pid <= 0 || start_time <= 0) return false;
  // The recorded identity, checked under g_lock, names the original child
  // throughout: ExitCode cannot consume the record and Spawn cannot replace
  // it between the check and the kill.
  std::lock_guard<std::mutex> guard(g_lock);
  auto it = g_children.find(pid);
  if (it == g_children.end() || it->second.start_time != start_time) return false;
  ReapCheck(pid, &it->second);
  if (it->second.exited) return false;
  return HostKill(pid, kHostSIGKILL) == 0;
}

bool Kill(int pid) {
  if (pid <= 0) return false;
  return HostKill(pid, kHostSIGKILL) == 0;
}

uint64_t AvailableMemory() {
  struct HostVmStatistics64 {
    uint32_t free_count;
    uint32_t active_count;
    uint32_t inactive_count;
    uint32_t wire_count;
    uint64_t zero_fill_count;
    uint64_t reactivations;
    uint64_t pageins;
    uint64_t pageouts;
    uint64_t faults;
    uint64_t cow_faults;
    uint64_t lookups;
    uint64_t hits;
    uint64_t purges;
    uint32_t purgeable_count;
    uint32_t speculative_count;
    uint64_t decompressions;
    uint64_t compressions;
    uint64_t swapins;
    uint64_t swapouts;
    uint32_t compressor_page_count;
    uint32_t throttled_count;
    uint64_t external_page_count;
    uint64_t internal_page_count;
    uint64_t total_uncompressed_pages_in_compressor;
  };
  using HostSelfFn = uint32_t (*)();
  using PageSizeFn = int (*)(uint32_t, uint64_t*);
  using StatisticsFn = int (*)(uint32_t, int, void*, uint32_t*);
  static HostSelfFn host_self = Host<HostSelfFn>("mach_host_self");
  static PageSizeFn page_size_fn = Host<PageSizeFn>("host_page_size");
  static StatisticsFn statistics_fn = Host<StatisticsFn>("host_statistics64");
  if (host_self == nullptr || page_size_fn == nullptr || statistics_fn == nullptr) return 0;
  uint32_t host = host_self();
  uint64_t page_size = 0;
  if (page_size_fn(host, &page_size) != 0 || page_size == 0) return 0;
  HostVmStatistics64 stats{};
  uint32_t count = sizeof(stats) / sizeof(uint32_t);
  constexpr int kHostVmInfo64 = 4;
  if (statistics_fn(host, kHostVmInfo64, &stats, &count) != 0) return 0;
  // Free plus the reclaimable queues, as Linux's MemAvailable estimates it.
  uint64_t pages = static_cast<uint64_t>(stats.free_count) + stats.inactive_count +
                   stats.speculative_count;
  return pages * page_size;
}

int WaitChild(int pid, int64_t start_time, int timeout_ms, intptr_t cancel_event,
              bool stop_on_low_memory) {
  if (pid <= 0 || start_time <= 0 || timeout_ms < 0) return -1;
  {
    std::lock_guard<std::mutex> guard(g_lock);
    auto it = g_children.find(pid);
    if (it == g_children.end() || it->second.start_time != start_time) return -1;
    it->second.waiters++;
  }
  const int cancel_fd = cancel_event != 0 ? static_cast<int>(cancel_event) - 1 : -1;
  const int64_t deadline = NowMs() + timeout_ms;
  int result = -1;
  for (;;) {
    {
      std::lock_guard<std::mutex> guard(g_lock);
      auto it = g_children.find(pid);
      if (it != g_children.end()) {
        ReapCheck(pid, &it->second);
        if (it->second.exited) {
          result = it->second.code;
          break;
        }
      }
    }
    int64_t remaining = deadline - NowMs();
    if (remaining <= 0) {
      result = -2;
      break;
    }
    if (cancel_fd >= 0) {
      HostPollFd poll_fd{cancel_fd, static_cast<short>(kHostPOLLIN), 0};
      int wait = static_cast<int>(remaining < 5 ? remaining : 5);
      if (HostPoll(&poll_fd, 1, wait) > 0 && (poll_fd.revents & kHostPOLLIN) != 0) {
        char byte = 0;
        HostRead(cancel_fd, &byte, 1);  // consume, as an auto-reset event does
        result = -3;
        break;
      }
    } else {
      SleepMs(static_cast<int>(remaining < 5 ? remaining : 5));
    }
    // AvailableMemory returns 0 when it cannot resolve the host counters;
    // that is "unknown", not "empty" — never stop a child on it.
    const uint64_t available = stop_on_low_memory ? AvailableMemory() : 0;
    if (stop_on_low_memory && available != 0 && available < 32 * 1024 * 1024) {
      result = -3;
      break;
    }
  }
  if (result == -2 || result == -3) {
    // The pinned identity still names the original child: end it and reap it
    // before returning, as the Windows wait does.
    HostKill(pid, kHostSIGKILL);
    for (;;) {
      {
        std::lock_guard<std::mutex> guard(g_lock);
        auto it = g_children.find(pid);
        if (it == g_children.end()) break;
        ReapCheck(pid, &it->second);
        if (it->second.exited) break;
      }
      SleepMs(1);
    }
  }
  {
    std::lock_guard<std::mutex> guard(g_lock);
    auto it = g_children.find(pid);
    if (it != g_children.end() && it->second.start_time == start_time) {
      it->second.waiters--;
      it->second.waitchild_done = true;
      MaybeErase(pid, it->second);
    }
  }
  return result;
}

bool JoinJob(int pid) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (!EnsureJob()) return false;
  if (pid == 0) return true;
  auto it = g_children.find(pid);
  if (it != g_children.end() && it->second.job_member) return true;
  // Adoption: binderd and servicemanager start before this job exists and
  // watch the device FIFO from their own startup, so a live process named
  // here joins by watching it. A process that never watches cannot be put
  // into the job from outside; the only caller adopts those two.
  return StartTime(pid) != 0;
}

intptr_t Lock(const std::u16string& name, int timeout_ms) {
  std::string dir = TmpDir() + "/gesher-zygote-locks";
  if (!MakeDirectory(dir)) return 0;
  int fd = HostOpen((dir + "/" + SanitizeName(name)).c_str(), kHostO_RDWR | kHostO_CREAT, 0644);
  if (fd < 0) return 0;
  using Fn = int (*)(int, int);
  static Fn flock_fn = Host<Fn>("flock");
  if (flock_fn == nullptr) {
    HostClose(fd);
    return 0;
  }
  // flock releases when the holder dies, which is WAIT_ABANDONED's outcome:
  // the lock is simply ours.
  if (timeout_ms < 0) {
    if (flock_fn(fd, kHostLOCK_EX) == 0) return static_cast<intptr_t>(fd) + 1;
    HostClose(fd);
    return 0;
  }
  const int64_t deadline = NowMs() + timeout_ms;
  for (;;) {
    if (flock_fn(fd, kHostLOCK_EX | kHostLOCK_NB) == 0) return static_cast<intptr_t>(fd) + 1;
    if (HostErrno() != kHostEAGAIN || NowMs() >= deadline) {
      HostClose(fd);
      return 0;
    }
    SleepMs(5);
  }
}

void Unlock(intptr_t handle) {
  if (handle == 0) return;
  int fd = static_cast<int>(handle) - 1;
  using Fn = int (*)(int, int);
  static Fn flock_fn = Host<Fn>("flock");
  if (flock_fn != nullptr) flock_fn(fd, kHostLOCK_UN);
  HostClose(fd);
}

intptr_t MakeEvent(const std::u16string& name) {
  std::string dir = TmpDir() + "/gesher-zygote-events";
  if (!MakeDirectory(dir)) return 0;
  std::string path = dir + "/" + SanitizeName(name);
  using MkfifoFn = int (*)(const char*, int);
  static MkfifoFn mkfifo_fn = Host<MkfifoFn>("mkfifo");
  if (mkfifo_fn == nullptr) return 0;
  if (mkfifo_fn(path.c_str(), 0600) != 0 && HostErrno() != kHostEEXIST) return 0;
  // O_RDWR never blocks and keeps the FIFO alive; O_NONBLOCK lets WaitEvent
  // lose a race for the byte without blocking past its timeout.
  int fd = HostOpen(path.c_str(), kHostO_RDWR | kHostO_NONBLOCK, 0);
  if (fd < 0) return 0;
  return static_cast<intptr_t>(fd) + 1;
}

bool WaitEvent(intptr_t handle, int timeout_ms) {
  if (handle == 0) return false;
  int fd = static_cast<int>(handle) - 1;
  const int64_t deadline = timeout_ms < 0 ? -1 : NowMs() + timeout_ms;
  for (;;) {
    int wait = -1;
    if (deadline >= 0) {
      int64_t remaining = deadline - NowMs();
      if (remaining <= 0) return false;
      wait = static_cast<int>(remaining);
    }
    HostPollFd poll_fd{fd, static_cast<short>(kHostPOLLIN), 0};
    int ready = HostPoll(&poll_fd, 1, wait);
    if (ready < 0) {
      if (HostErrno() == kHostEINTR) continue;
      return false;
    }
    if (ready == 0) return false;
    char byte = 0;
    if (HostRead(fd, &byte, 1) == 1) return true;  // consumed: auto-reset
    // Another waiter took the byte; keep waiting for the next signal.
  }
}

bool SignalEvent(const std::u16string& name) {
  std::string path = TmpDir() + "/gesher-zygote-events/" + SanitizeName(name);
  int fd = HostOpen(path.c_str(), kHostO_WRONLY | kHostO_NONBLOCK, 0);
  if (fd < 0) return false;  // no event by that name, or no reader holds it
  char byte = 1;
  long written = HostWrite(fd, &byte, 1);
  bool ok = written == 1 || HostErrno() == kHostEAGAIN;  // full: already signaled
  HostClose(fd);
  return ok;
}

bool WaitForBinder(const std::u16string& device, int broker_pid, int timeout_ms) {
  if (device.empty() || broker_pid <= 0 || timeout_ms < 0) return false;
  std::string path = TmpDir() + "/gesher-binder-" + ToUtf8(device) + ".sock";
  if (path.size() >= 104) return false;  // sockaddr_un's sun_path
  using SocketFn = int (*)(int, int, int);
  using ConnectFn = int (*)(int, const void*, uint32_t);
  using GetsockoptFn = int (*)(int, int, int, void*, uint32_t*);
  static SocketFn socket_fn = Host<SocketFn>("socket");
  static ConnectFn connect_fn = Host<ConnectFn>("connect");
  static GetsockoptFn getsockopt_fn = Host<GetsockoptFn>("getsockopt");
  if (socket_fn == nullptr || connect_fn == nullptr || getsockopt_fn == nullptr) return false;
  const int64_t deadline = NowMs() + timeout_ms;
  auto remaining = [&]() -> int64_t {
    int64_t left = deadline - NowMs();
    return left > 0 ? left : 0;
  };
  auto broker_alive = [&]() { return StartTime(broker_pid) != 0; };

  int sock = -1;
  for (;;) {
    if (!broker_alive()) return false;
    sock = socket_fn(kHostAF_UNIX, kHostSOCK_STREAM, 0);
    if (sock < 0) return false;
    struct HostSockaddrUn {
      uint8_t sun_len;
      uint8_t sun_family;
      char sun_path[104];
    } address{};
    address.sun_len = static_cast<uint8_t>(sizeof(address));
    address.sun_family = static_cast<uint8_t>(kHostAF_UNIX);
    memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (connect_fn(sock, &address, sizeof(address)) == 0) break;
    int error = HostErrno();
    HostClose(sock);
    sock = -1;
    if (remaining() == 0 || (error != kHostENOENT && error != kHostECONNREFUSED)) return false;
    SleepMs(10);
  }
  struct SockGuard {
    int fd;
    ~SockGuard() { HostClose(fd); }
  } guard{sock};

  int peer_pid = 0;
  uint32_t peer_length = sizeof(peer_pid);
  if (getsockopt_fn(sock, kHostSOL_LOCAL, kHostLOCAL_PEERPID, &peer_pid, &peer_length) != 0 ||
      peer_pid != broker_pid) {
    return false;
  }
  auto transfer = [&](void* bytes, size_t size, bool write) {
    auto* cursor = static_cast<unsigned char*>(bytes);
    while (size > 0) {
      HostPollFd poll_fd{sock, static_cast<short>(write ? 0x0004 : kHostPOLLIN), 0};
      int64_t left = remaining();
      if (left == 0) return false;
      int ready = HostPoll(&poll_fd, 1, static_cast<int>(left < 20 ? left : 20));
      if (ready < 0) {
        if (HostErrno() == kHostEINTR) continue;
        return false;
      }
      if (ready == 0) {
        if (!broker_alive()) return false;
        continue;
      }
      long n = write ? HostWrite(sock, cursor, size) : HostRead(sock, cursor, size);
      if (n < 0) {
        if (HostErrno() == kHostEINTR || HostErrno() == kHostEAGAIN) continue;
        return false;
      }
      if (n == 0) return false;
      cursor += n;
      size -= static_cast<size_t>(n);
    }
    return true;
  };
  uint32_t hello[]{5 * sizeof(uint32_t), binder_wire::kHelloProc, binder_wire::kMagic,
                   binder_wire::kVersion, static_cast<uint32_t>(getpid()), 10000};
  uint32_t length = 0;
  unsigned char reply[16]{};
  if (!transfer(hello, sizeof(hello), true) || !transfer(&length, sizeof(length), false) ||
      length != sizeof(reply) || !transfer(reply, sizeof(reply), false)) {
    return false;
  }
  int32_t status;
  uint32_t process;
  memcpy(&status, reply, sizeof(status));
  memcpy(&process, reply + 4, sizeof(process));
  return status == 0 && process != 0 && broker_alive();
}

std::u16string CommandLine() {
  const int argc = *_NSGetArgc();
  char** argv = *_NSGetArgv();
  std::u16string command;
  for (int i = 0; i < argc; i++) {
    if (i > 0) command.push_back(u' ');
    command += QuoteArg(ToUtf16(argv[i]));
  }
  return command;
}

std::u16string ExePath() {
  using Fn = int (*)(char*, uint32_t*);
  static Fn fn = Host<Fn>("_NSGetExecutablePath");
  if (fn == nullptr) return {};
  uint32_t size = 1024;
  std::vector<char> buffer(size);
  if (fn(buffer.data(), &size) != 0) {
    buffer.resize(size);
    if (fn(buffer.data(), &size) != 0) return {};
  }
  std::string path(buffer.data());
  using RealpathFn = char* (*)(const char*, char*);
  static RealpathFn realpath_fn = Host<RealpathFn>("realpath");
  if (realpath_fn != nullptr) {
    std::vector<char> resolved(4096);
    if (realpath_fn(path.c_str(), resolved.data()) != nullptr) path = resolved.data();
  }
  return ToUtf16(path);
}

}  // namespace zygote
}  // namespace gesher
