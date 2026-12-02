// gesher bionic shim: creating processes from native code, Darwin backend.
//
// Darwin has a real fork and a real exec, so this backend is the direct
// model process_bionic.cc emulates on Win32: fork() clones, execve()
// replaces the image (an ELF program through gesher-exec, a #! script
// through its interpreter, a host binary as itself), waitpid() collects
// real children with Linux status words (gesher_posix translates).
// system(), popen() and posix_spawn() are fork + exec, as on Linux.

#include "../shim_internal.h"

#include <gesher/bionic_shim.h>
#include <gesher/fork.h>
#include <gesher/logging.h>
#include <gesher/resource_limits.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../system_cacerts.h"

extern "C" int gesher_kill_other(pid_t pid, int sig);
extern "C" int _NSGetExecutablePath(char* buf, uint32_t* bufsize);

namespace gesher::bionic {

std::mutex g_popen_mutex;
std::map<void*, pid_t> g_popen;  // stream -> child pid

namespace {

using CloseFn = int (BIONIC_SYSV*)(int);
using FcntlFn = int (BIONIC_SYSV*)(int, int, uint64_t);
CloseFn g_close = nullptr;
FcntlFn g_fcntl = nullptr;

std::vector<std::string> FromList(char* const list[]) {
  std::vector<std::string> out;
  if (list != nullptr) {
    for (size_t i = 0; list[i] != nullptr; ++i) out.emplace_back(list[i]);
  }
  return out;
}

bool CurrentEnv(std::vector<std::string>* out) {
  *out = FromList(environ);
  return true;
}

// --- program resolution --------------------------------------------------------

// gesher-exec, the ELF runner, sits next to this process's executable.
std::string ElfRunnerPath() {
  char path[4096];
  uint32_t size = sizeof(path);
  if (_NSGetExecutablePath(path, &size) != 0) return "gesher-exec";
  std::string self(path);
  const size_t slash = self.rfind('/');
  return (slash == std::string::npos ? std::string() : self.substr(0, slash + 1)) +
         "gesher-exec";
}

struct Resolved {
  std::string host_path;              // what execve runs
  std::vector<std::string> argv;      // its argv (argv[0] included)
};

// Resolves a guest program path to the host exec: an ELF file runs under
// gesher-exec (argv: gesher-exec, guest path, guest argv[1..]); a #! script
// runs its interpreter (guest-resolved the same way, one level); anything
// else execs as itself. Returns false with errno set.
bool ResolveProgram(const std::string& guest_path, const std::vector<std::string>& argv,
                    Resolved* out, int depth = 0) {
  const int fd = open(guest_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char magic[256];
  const ssize_t n = read(fd, magic, sizeof(magic));
  close(fd);
  if (n < 4) return errno = ENOEXEC, false;
  if (std::memcmp(magic, "\x7f" "ELF", 4) == 0) {
    out->host_path = ElfRunnerPath();
    out->argv = {"gesher-exec", guest_path};
    out->argv.insert(out->argv.end(), argv.begin() + (argv.empty() ? 0 : 1), argv.end());
    return true;
  }
  if (magic[0] == '#' && magic[1] == '!' && depth == 0) {
    std::string line(magic + 2, static_cast<size_t>(n) - 2);
    const size_t nl = line.find('\n');
    if (nl != std::string::npos) line.resize(nl);
    // Interpreter is the first word; one optional argument follows (Linux).
    const size_t sp = line.find_first_of(" \t");
    std::string interp = sp == std::string::npos ? line : line.substr(0, sp);
    std::string arg;
    if (sp != std::string::npos) {
      const size_t arg_start = line.find_first_not_of(" \t", sp);
      if (arg_start != std::string::npos) arg = line.substr(arg_start);
    }
    if (interp.empty()) return errno = ENOEXEC, false;
    std::vector<std::string> interp_argv{interp};
    if (!arg.empty()) interp_argv.push_back(arg);
    interp_argv.push_back(guest_path);
    interp_argv.insert(interp_argv.end(), argv.begin() + (argv.empty() ? 0 : 1), argv.end());
    return ResolveProgram(interp, interp_argv, out, depth + 1);
  }
  out->host_path = guest_path;
  out->argv = argv;
  return true;
}

// PATH search over the guest PATH (execvp/execvpe/posix_spawnp).
bool SearchProgram(const std::string& file, const std::vector<std::string>& env,
                   std::string* found) {
  if (file.find('/') != std::string::npos) {
    *found = file;
    return true;
  }
  std::string path = "/usr/bin:/bin:/system/bin";
  for (const std::string& entry : env) {
    if (entry.rfind("PATH=", 0) == 0) path = entry.substr(5);
  }
  int saved = ENOENT;
  size_t pos = 0;
  while (pos <= path.size()) {
    const size_t colon = path.find(':', pos);
    std::string dir = path.substr(pos, colon == std::string::npos ? colon : colon - pos);
    if (dir.empty()) dir = ".";
    std::string candidate = dir + "/" + file;
    if (access(candidate.c_str(), X_OK) == 0) {
      *found = candidate;
      return true;
    }
    if (errno == EACCES) saved = EACCES;
    if (colon == std::string::npos) break;
    pos = colon + 1;
  }
  errno = saved;
  return false;
}

// Runs the resolved program image. Returns only on failure (errno set).
int ExecResolved(const std::string& guest_path, const std::vector<std::string>& argv,
                 const std::vector<std::string>& env) {
  Resolved resolved;
  if (!ResolveProgram(guest_path, argv, &resolved)) return -1;
  std::vector<char*> c_argv;
  for (const std::string& a : resolved.argv) c_argv.push_back(const_cast<char*>(a.c_str()));
  c_argv.push_back(nullptr);
  std::vector<char*> c_env;
  for (const std::string& e : env) c_env.push_back(const_cast<char*>(e.c_str()));
  c_env.push_back(nullptr);
  return execve(resolved.host_path.c_str(), c_argv.data(), c_env.data());
}

int DoExec(const char* path, char* const argv[], char* const envp[], bool search) {
  if (path == nullptr || argv == nullptr) return errno = EFAULT, -1;
  std::vector<std::string> args = FromList(argv);
  if (args.empty()) args.push_back(path);
  std::vector<std::string> env;
  if (envp) env = FromList(envp);
  else if (!CurrentEnv(&env)) return -1;
  std::string program = path;
  if (search && !SearchProgram(program, env, &program)) return -1;
  return ExecResolved(program, args, env);
}

int BIONIC_SYSV Execve(const char* path, char* const argv[], char* const envp[]) {
  return DoExec(path, argv, envp, false);
}
int BIONIC_SYSV Execv(const char* path, char* const argv[]) {
  return DoExec(path, argv, nullptr, false);
}
int BIONIC_SYSV Execvp(const char* file, char* const argv[]) {
  return DoExec(file, argv, nullptr, true);
}
int BIONIC_SYSV Execvpe(const char* file, char* const argv[], char* const envp[]) {
  return DoExec(file, argv, envp, true);
}

// For compat/libcore's UNIXProcess natives (process_darwin.cc): execvp
// semantics over the guest PATH, ELF programs through gesher-exec.
extern "C" int gesher_exec_guest(const char* file, char* const argv[], char* const envp[]) {
  return DoExec(file, argv, envp, true);
}

std::vector<char*> ListArgv(const char* first, SysvVaList* args) {
  std::vector<char*> argv{const_cast<char*>(first)};
  if (first != nullptr) {
    while (auto* argument = reinterpret_cast<char*>(NextGp(args))) {
      argv.push_back(argument);
    }
    argv.push_back(nullptr);
  }
  return argv;
}

extern "C" int BIONIC_SYSV gesher_bionic_vexecl(const char* path, const char* first,
                                               VaListArg* args_in) {
  GESHER_VA_PROLOGUE(args_in);
  std::vector<char*> argv = ListArgv(first, ap);
  return Execv(path, argv.data());
}
extern "C" int BIONIC_SYSV gesher_bionic_vexeclp(const char* file, const char* first,
                                                VaListArg* args_in) {
  GESHER_VA_PROLOGUE(args_in);
  std::vector<char*> argv = ListArgv(first, ap);
  return Execvp(file, argv.data());
}
extern "C" int BIONIC_SYSV gesher_bionic_vexecle(const char* path, const char* first,
                                                 VaListArg* args_in) {
  GESHER_VA_PROLOGUE(args_in);
  std::vector<char*> argv = ListArgv(first, ap);
  auto envp = reinterpret_cast<char* const*>(NextGp(ap));
  static char* const kEmpty[] = {nullptr};
  return Execve(path, argv.data(), envp != nullptr ? envp : kEmpty);
}

extern "C" void gesher_bionic_execl();
extern "C" void gesher_bionic_execlp();
extern "C" void gesher_bionic_execle();
#if defined(__APPLE__)
asm(".text\n" GESHER_VA_TRAMPOLINE_AAPCS64("gesher_bionic_execl", "gesher_bionic_vexecl", "-48",
                                           "-128", "x2"));
asm(".text\n" GESHER_VA_TRAMPOLINE_AAPCS64("gesher_bionic_execlp", "gesher_bionic_vexeclp", "-48",
                                           "-128", "x2"));
asm(".text\n" GESHER_VA_TRAMPOLINE_AAPCS64("gesher_bionic_execle", "gesher_bionic_vexecle", "-48",
                                           "-128", "x2"));
#else
asm(GESHER_VA_TRAMPOLINE("gesher_bionic_execl", "gesher_bionic_vexecl", "16", "%rdx"));
asm(GESHER_VA_TRAMPOLINE("gesher_bionic_execlp", "gesher_bionic_vexeclp", "16", "%rdx"));
asm(GESHER_VA_TRAMPOLINE("gesher_bionic_execle", "gesher_bionic_vexecle", "16", "%rdx"));
#endif

// --- waitpid / wait / wait4 ----------------------------------------------------

bool IsChild(int pid) {
  // A tracee whose exit is this process's to report through wait4.
  struct BsdInfo {
    uint32_t pbi_flags;
    uint32_t pbi_status;
    uint32_t pbi_xstatus;
    uint32_t pbi_pid;
    uint32_t pbi_ppid;
    uint8_t rest[232];
  };
  using Fn = int (*)(int, int, uint64_t, void*, int);
  static Fn proc_pidinfo = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "proc_pidinfo"));
  if (proc_pidinfo == nullptr) return false;
  BsdInfo info{};
  if (proc_pidinfo(pid, 3 /* PROC_PIDTBSDINFO */, 0, &info, sizeof(info)) <= 0) return false;
  return static_cast<int>(info.pbi_ppid) == getpid();
}

std::atomic<bool> g_child_wait_changed{false};

int WaitImpl(int pid, int* status, int options, void* rusage) {
  // Ptrace stops and non-child tracee exits are reported alongside real
  // children (PtraceWaitPoll); a blocking wait polls both.
  while (true) {
    bool traced = false;
    if (int got = PtraceWaitPoll(pid, options, status, &traced, &IsChild); got != 0) {
      return got;
    }
    const int result = wait4(pid, status, options | WNOHANG,
                             static_cast<struct rusage*>(rusage));
    if (result != 0) return result;
    if (options & WNOHANG) return traced ? 0 : result;
    if (!traced) {
      // No tracees: a plain blocking wait (ECHILD and all).
      return wait4(pid, status, options, static_cast<struct rusage*>(rusage));
    }
    struct timespec ts{0, 5 * 1000000};
    nanosleep(&ts, nullptr);
  }
}

int BIONIC_SYSV Waitpid(int pid, int* status, int options) {
  return WaitImpl(pid, status, options, nullptr);
}
int BIONIC_SYSV Wait(int* status) { return WaitImpl(-1, status, 0, nullptr); }
int BIONIC_SYSV Wait4(int pid, int* status, int options, void* rusage) {
  return WaitImpl(pid, status, options, rusage);
}

// --- system / popen --------------------------------------------------------------


int BIONIC_SYSV System(const char* command) {
  if (command == nullptr) return 1;  // a shell is available
  std::vector<std::string> env;
  if (!CurrentEnv(&env)) return -1;
  const pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    ExecResolved("/system/bin/sh", {"sh", "-c", command}, env);
    _exit(127);
  }
  void (*old_int)(int) = signal(SIGINT, SIG_IGN);
  void (*old_quit)(int) = signal(SIGQUIT, SIG_IGN);
  sigset_t set, old_set;
  sigemptyset(&set);
  sigaddset(&set, SIGCHLD);
  sigprocmask(SIG_BLOCK, &set, &old_set);
  int status = 0;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  sigprocmask(SIG_SETMASK, &old_set, nullptr);
  signal(SIGINT, old_int);
  signal(SIGQUIT, old_quit);
  return waited < 0 ? -1 : status;
}

void* BIONIC_SYSV Popen(const char* command, const char* mode) {
  if (command == nullptr || mode == nullptr) return errno = EINVAL, nullptr;
  const bool reading = mode[0] == 'r';
  if (!reading && mode[0] != 'w') return errno = EINVAL, nullptr;
  std::vector<std::string> env;
  if (!CurrentEnv(&env)) return nullptr;
  int fds[2];
  if (pipe(fds) != 0) return nullptr;
  const pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return nullptr;
  }
  if (pid == 0) {
    if (reading) {
      dup2(fds[1], STDOUT_FILENO);
    } else {
      dup2(fds[0], STDIN_FILENO);
    }
    close(fds[0]);
    close(fds[1]);
    ExecResolved("/system/bin/sh", {"sh", "-c", command}, env);
    _exit(127);
  }
  close(reading ? fds[1] : fds[0]);
  FILE* stream = fdopen(reading ? fds[0] : fds[1], mode);
  if (stream == nullptr) {
    close(reading ? fds[0] : fds[1]);
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_popen_mutex);
  g_popen[stream] = pid;
  return stream;
}

int BIONIC_SYSV Pclose(void* stream) {
  pid_t pid = -1;
  {
    std::lock_guard<std::mutex> lock(g_popen_mutex);
    auto it = g_popen.find(stream);
    if (it == g_popen.end()) return errno = EINVAL, -1;
    pid = it->second;
    g_popen.erase(it);
  }
  fclose(static_cast<FILE*>(stream));
  int status = 0;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  return waited < 0 ? -1 : status;
}

// --- posix_spawn -----------------------------------------------------------------

struct BionicFileActions {
  struct Action {
    enum Kind { kOpen, kClose, kDup2, kChdir, kFchdir } kind;
    int fd = -1;
    int new_fd = -1;
    std::string path;
    int flags = 0;
    uint32_t mode = 0;
  };
  std::vector<Action> actions;
};

struct BionicSpawnattr {
  int16_t flags = 0;
  int pgroup = 0;
  sigset_t sigmask{};
  sigset_t sigdefault{};
};

int BIONIC_SYSV FaInit(BionicFileActions** p) {
  if (p == nullptr) return EINVAL;
  *p = new BionicFileActions();
  return 0;
}
int BIONIC_SYSV FaDestroy(BionicFileActions** p) {
  if (p == nullptr || *p == nullptr) return EINVAL;
  delete *p;
  *p = nullptr;
  return 0;
}
int BIONIC_SYSV FaAddOpen(BionicFileActions** p, int fd, const char* path, int flags,
                          uint32_t mode) {
  if (p == nullptr || *p == nullptr || path == nullptr) return EINVAL;
  (*p)->actions.push_back({BionicFileActions::Action::kOpen, fd, -1, path, flags, mode});
  return 0;
}
int BIONIC_SYSV FaAddClose(BionicFileActions** p, int fd) {
  if (p == nullptr || *p == nullptr) return EINVAL;
  (*p)->actions.push_back({BionicFileActions::Action::kClose, fd, -1, {}, 0, 0});
  return 0;
}
int BIONIC_SYSV FaAddDup2(BionicFileActions** p, int fd, int new_fd) {
  if (p == nullptr || *p == nullptr) return EINVAL;
  (*p)->actions.push_back({BionicFileActions::Action::kDup2, fd, new_fd, {}, 0, 0});
  return 0;
}
int BIONIC_SYSV FaAddChdir(BionicFileActions** p, const char* path) {
  if (p == nullptr || *p == nullptr || path == nullptr) return EINVAL;
  (*p)->actions.push_back({BionicFileActions::Action::kChdir, -1, -1, path, 0, 0});
  return 0;
}
int BIONIC_SYSV FaAddFchdir(BionicFileActions** p, int fd) {
  if (p == nullptr || *p == nullptr) return EINVAL;
  (*p)->actions.push_back({BionicFileActions::Action::kFchdir, fd, -1, {}, 0, 0});
  return 0;
}

int BIONIC_SYSV AttrInit(BionicSpawnattr** p) {
  if (p == nullptr) return EINVAL;
  *p = new BionicSpawnattr();
  return 0;
}
int BIONIC_SYSV AttrDestroy(BionicSpawnattr** p) {
  if (p == nullptr || *p == nullptr) return EINVAL;
  delete *p;
  *p = nullptr;
  return 0;
}
int BIONIC_SYSV AttrSetflags(BionicSpawnattr** p, int16_t flags) {
  if (p == nullptr || *p == nullptr) return EINVAL;
  (*p)->flags = flags;
  return 0;
}
int BIONIC_SYSV AttrGetflags(BionicSpawnattr** p, int16_t* flags) {
  if (p == nullptr || *p == nullptr || flags == nullptr) return EINVAL;
  *flags = (*p)->flags;
  return 0;
}
int BIONIC_SYSV AttrSetpgroup(BionicSpawnattr** p, int pgroup) {
  if (p == nullptr || *p == nullptr) return EINVAL;
  (*p)->pgroup = pgroup;
  return 0;
}
int BIONIC_SYSV AttrSetsigmask(BionicSpawnattr** p, const sigset_t* mask) {
  if (p == nullptr || *p == nullptr || mask == nullptr) return EINVAL;
  (*p)->sigmask = *mask;
  return 0;
}
int BIONIC_SYSV AttrSetsigdefault(BionicSpawnattr** p, const sigset_t* set) {
  if (p == nullptr || *p == nullptr || set == nullptr) return EINVAL;
  (*p)->sigdefault = *set;
  return 0;
}
int BIONIC_SYSV AttrStubIntArg(BionicSpawnattr**, int) { return 0; }
int BIONIC_SYSV AttrStubPtrArg(BionicSpawnattr**, void*) { return 0; }

[[noreturn]] void SpawnChildFail(int error_fd, int error) {
  const int value = error;
  const ssize_t ignored = write(error_fd, &value, sizeof(value));
  (void)ignored;
  _exit(127);
}

int SpawnImpl(int* pid_out, const char* path, const BionicFileActions* fa,
              const BionicSpawnattr* attr, char* const argv[], char* const envp[],
              bool search) {
  if (path == nullptr || argv == nullptr) return EFAULT;
  std::vector<std::string> args = FromList(argv);
  if (args.empty()) args.push_back(path);
  std::vector<std::string> env;
  if (envp) env = FromList(envp);
  else if (!CurrentEnv(&env)) return errno;
  std::string program = path;
  if (search && !SearchProgram(program, env, &program)) return errno;
  int error_pipe[2];
  if (pipe2(error_pipe, O_CLOEXEC) != 0) return errno;
  const pid_t pid = fork();
  if (pid < 0) {
    const int error = errno;
    close(error_pipe[0]);
    close(error_pipe[1]);
    return error;
  }
  if (pid == 0) {
    close(error_pipe[0]);
    if (attr != nullptr) {
      if (attr->flags & POSIX_SPAWN_SETSID) {
        if (setsid() < 0) SpawnChildFail(error_pipe[1], errno);
      } else if (attr->flags & POSIX_SPAWN_SETPGROUP) {
        if (setpgid(0, attr->pgroup) < 0) SpawnChildFail(error_pipe[1], errno);
      }
      if (attr->flags & POSIX_SPAWN_RESETIDS) {
        setuid(getuid());
        setgid(getgid());
      }
      if (attr->flags & POSIX_SPAWN_SETSIGDEF) {
        for (int sig = 1; sig < 32; ++sig) {
          if (sigismember(&attr->sigdefault, sig)) signal(sig, SIG_DFL);
        }
      }
      if (attr->flags & POSIX_SPAWN_SETSIGMASK) {
        sigprocmask(SIG_SETMASK, &attr->sigmask, nullptr);
      }
    }
    if (fa != nullptr) {
      for (const auto& action : fa->actions) {
        switch (action.kind) {
          case BionicFileActions::Action::kOpen: {
            const int fd = open(action.path.c_str(), action.flags, action.mode);
            if (fd < 0) SpawnChildFail(error_pipe[1], errno);
            if (fd != action.fd) {
              if (dup2(fd, action.fd) < 0) SpawnChildFail(error_pipe[1], errno);
              close(fd);
            }
            break;
          }
          case BionicFileActions::Action::kClose:
            close(action.fd);
            break;
          case BionicFileActions::Action::kDup2:
            if (dup2(action.fd, action.new_fd) < 0) SpawnChildFail(error_pipe[1], errno);
            break;
          case BionicFileActions::Action::kChdir:
            if (chdir(action.path.c_str()) < 0) SpawnChildFail(error_pipe[1], errno);
            break;
          case BionicFileActions::Action::kFchdir:
            if (fchdir(action.fd) < 0) SpawnChildFail(error_pipe[1], errno);
            break;
        }
      }
    }
    ExecResolved(program, args, env);
    SpawnChildFail(error_pipe[1], errno);
  }
  close(error_pipe[1]);
  int child_error = 0;
  const ssize_t n = read(error_pipe[0], &child_error, sizeof(child_error));
  close(error_pipe[0]);
  if (n == static_cast<ssize_t>(sizeof(child_error))) {
    waitpid(pid, nullptr, 0);
    return child_error;
  }
  if (pid_out != nullptr) *pid_out = pid;
  return 0;
}

int BIONIC_SYSV PosixSpawn(int* pid, const char* path, const BionicFileActions* const* fa,
                           const BionicSpawnattr* const* attr, char* const argv[],
                           char* const envp[]) {
  return SpawnImpl(pid, path, fa != nullptr ? *fa : nullptr,
                   attr != nullptr ? *attr : nullptr, argv, envp, false);
}
int BIONIC_SYSV PosixSpawnp(int* pid, const char* file, const BionicFileActions* const* fa,
                            const BionicSpawnattr* const* attr, char* const argv[],
                            char* const envp[]) {
  return SpawnImpl(pid, file, fa != nullptr ? *fa : nullptr,
                   attr != nullptr ? *attr : nullptr, argv, envp, true);
}

// --- close_range / closefrom -------------------------------------------------------

int BIONIC_SYSV CloseRange(unsigned first, unsigned last, int flags) {
  if (first > last) return errno = EINVAL, -1;
  const unsigned cap = std::min<unsigned>(last, 65535);
  if (flags & CLOSE_RANGE_CLOEXEC) {
    for (unsigned fd = first; fd <= cap; ++fd) {
      const int current =
          g_fcntl != nullptr ? g_fcntl(static_cast<int>(fd), F_GETFD, 0)
                             : fcntl(static_cast<int>(fd), F_GETFD);
      if (current >= 0) {
        if (g_fcntl != nullptr) g_fcntl(static_cast<int>(fd), F_SETFD, current | FD_CLOEXEC);
        else fcntl(static_cast<int>(fd), F_SETFD, current | FD_CLOEXEC);
      }
    }
    return 0;
  }
  for (unsigned fd = first; fd <= cap; ++fd) {
    if (g_close != nullptr) g_close(static_cast<int>(fd));
    else close(static_cast<int>(fd));
  }
  return 0;
}

void BIONIC_SYSV Closefrom(int lowest) {
  if (lowest < 0) lowest = 0;
  CloseRange(static_cast<unsigned>(lowest), 65535, 0);
}

// --- fork --------------------------------------------------------------------------

struct ForkHooks {
  int (BIONIC_SYSV* try_prepare)();
  void (BIONIC_SYSV* parent)();
  void (BIONIC_SYSV* child)();
  int (BIONIC_SYSV* mapping)(int op);
};

std::mutex g_fork_mutex;  // one fork at a time (not in the fork set: the forker's)
const ForkHooks* g_fork_hooks = nullptr;

bool TryTranslatorLocks() {
  return g_fork_hooks == nullptr || g_fork_hooks->try_prepare == nullptr ||
         g_fork_hooks->try_prepare() != 0;
}
void ReleaseTranslatorLocks() {
  if (g_fork_hooks != nullptr && g_fork_hooks->parent != nullptr) g_fork_hooks->parent();
}
bool TranslatorMapping(int op) {
  return g_fork_hooks == nullptr || g_fork_hooks->mapping == nullptr ||
         g_fork_hooks->mapping(op) != 0;
}
bool TranslatorRoundBegin() { return TranslatorMapping(0); }
void TranslatorRoundEnd() { TranslatorMapping(1); }

int BIONIC_SYSV GuestFork(int exit_signal, int run_atfork, const ForkHooks* hooks) {
  (void)exit_signal;  // the host sends SIGCHLD; a raw clone's exit signal is
                      // the syscall layer's business (clone(2) in gesher_posix)
  if (run_atfork) RunAtforkPrepare();
  std::unique_lock<std::mutex> serial(g_fork_mutex);
  PthreadForkPrepare();
  g_fork_hooks = hooks;
  gesher::SetForkExtraTry(&TryTranslatorLocks, &ReleaseTranslatorLocks,
                          &TranslatorRoundBegin, &TranslatorRoundEnd);
  const pid_t pid = fork();
  const int error = errno;
  gesher::SetForkExtraTry(nullptr, nullptr, nullptr, nullptr);
  g_fork_hooks = nullptr;
  if (pid < 0) {
    serial.unlock();
    if (run_atfork) RunAtforkParent();
    return errno = error, -1;
  }
  if (pid == 0) {
    if (hooks != nullptr && hooks->child != nullptr) hooks->child();
    TranslatorMapping(2);
    PthreadForkChild();
    SignalForkChild();
    PtraceForkChild();
    {
      std::lock_guard<std::mutex> lock(g_popen_mutex);
      g_popen.clear();
    }
    serial.unlock();
    if (run_atfork) RunAtforkChild();
    return 0;
  }
  ReleaseTranslatorLocks();
  TranslatorMapping(1);
  serial.unlock();
  if (run_atfork) RunAtforkParent();
  return pid;
}

int BIONIC_SYSV Fork() { return GuestFork(SIGCHLD, 1, nullptr); }
int BIONIC_SYSV Vfork() { return GuestFork(SIGCHLD, 1, nullptr); }

unsigned BIONIC_SYSV SignalExitCodeForTranslator(int sig) {
  return static_cast<unsigned>(128 + sig);
}

[[noreturn]] void BIONIC_SYSV ExitThreadRaw(int code) {
  if (OnlyProgramThread()) _exit(code);
  pthread_exit(nullptr);
  _exit(code);
}

}  // namespace

int KillOtherProcess(int pid, int sig) { return gesher_kill_other(pid, sig); }

void ChildWaitStateChanged() { g_child_wait_changed.store(true); }

void RegisterProcess(SymbolTable& t) {
  auto original = [&t](const char* name) -> void* {
    auto it = t.find(name);
    return it != t.end() ? it->second : nullptr;
  };
  g_close = reinterpret_cast<CloseFn>(original("close"));
  g_fcntl = reinterpret_cast<FcntlFn>(original("fcntl"));
#define E(name, fn) t[name] = reinterpret_cast<void*>(&fn)
  E("fork", Fork);
  E("vfork", Vfork);
  E("__gesher_fork", GuestFork);
  E("__gesher_exit_thread", ExitThreadRaw);
  E("__gesher_signal_exit_code", SignalExitCodeForTranslator);
  E("execve", Execve);
  E("execv", Execv);
  E("execvp", Execvp);
  E("execvpe", Execvpe);
  E("execl", gesher_bionic_execl);
  E("execlp", gesher_bionic_execlp);
  E("execle", gesher_bionic_execle);
  E("__gesher_vexecl", gesher_bionic_vexecl);
  E("__gesher_vexeclp", gesher_bionic_vexeclp);
  E("__gesher_vexecle", gesher_bionic_vexecle);
  E("waitpid", Waitpid);
  E("wait", Wait);
  E("wait4", Wait4);
  E("system", System);
  E("popen", Popen);
  E("pclose", Pclose);
  E("posix_spawn", PosixSpawn);
  E("posix_spawnp", PosixSpawnp);
  E("posix_spawn_file_actions_init", FaInit);
  E("posix_spawn_file_actions_destroy", FaDestroy);
  E("posix_spawn_file_actions_addopen", FaAddOpen);
  E("posix_spawn_file_actions_addclose", FaAddClose);
  E("posix_spawn_file_actions_adddup2", FaAddDup2);
  E("posix_spawn_file_actions_addchdir_np", FaAddChdir);
  E("posix_spawn_file_actions_addfchdir_np", FaAddFchdir);
  E("posix_spawnattr_init", AttrInit);
  E("posix_spawnattr_destroy", AttrDestroy);
  E("posix_spawnattr_setflags", AttrSetflags);
  E("posix_spawnattr_getflags", AttrGetflags);
  E("posix_spawnattr_setpgroup", AttrSetpgroup);
  E("posix_spawnattr_setsigmask", AttrSetsigmask);
  E("posix_spawnattr_setsigmask64", AttrSetsigmask);
  E("posix_spawnattr_setsigdefault", AttrSetsigdefault);
  E("posix_spawnattr_setsigdefault64", AttrSetsigdefault);
  E("posix_spawnattr_setschedparam", AttrStubPtrArg);
  E("posix_spawnattr_setschedpolicy", AttrStubIntArg);
  E("close_range", CloseRange);
  E("closefrom", Closefrom);
#undef E
  WrapSystemCacerts(t);
  WrapResourceLimits(t);
}

}  // namespace gesher::bionic

GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::g_popen_mutex);
