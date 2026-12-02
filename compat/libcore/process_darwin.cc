// Gesher: java.lang.UNIXProcess's natives on macOS (docs/exec.md).
//
// libcore's ProcessBuilder.start() and Runtime.exec() end in UNIXProcess,
// whose natives (ojluni's UNIXProcess_md.c) fork and exec. Darwin has
// both, so this file implements the same four natives the direct way,
// over gesher-base's POSIX layer (its fork carries the fork set; its
// execve carries the guest signal mask and storage identity):
//
//   forkAndExec   creates the stdio pipes (or uses the fds ProcessBuilder
//                 redirects to), forks, and in the child dup2s the stdio
//                 ends onto 0/1/2, chdirs, and execs through
//                 gesher_exec_guest (compat/bionic's execvp: PATH search
//                 over the guest PATH, ELF programs through gesher-exec,
//                 #! scripts through their interpreter). An exec failure
//                 reports its errno to the parent over a CLOEXEC pipe, as
//                 UNIXProcess_md.c does, so the IOException carries
//                 "error=<errno>, <text>" as on Linux. Returns the pid
//                 (the host pid, which is also the guest pid).
//   waitForProcessExit  waitpid; returns the exit code, or 0x80 + the
//                 Linux signal number, as Java expects.
//   destroyProcess  SIGTERM through gesher-base's cross-process signal
//                 delivery (gesher_kill_other), so a Gesher child runs
//                 its own SIGTERM handler.
//   destroyProcessForcibly  SIGKILL the same way (0x80 + 9 = 137).
//   initIDs       nothing to do.
//
// The Windows file (process.cc) implements the same contract with
// CreateProcessW; the log lines match it.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <jni.h>
#include <nativehelper/JNIHelp.h>

#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// gesher-base: kill() of another process through its signal mailbox
// (compat/posix/src/darwin/process_darwin.cc).
extern "C" int gesher_kill_other(pid_t pid, int sig);
// compat/bionic's guest execvp (darwin/process_bionic_darwin.cc).
extern "C" int gesher_exec_guest(const char* file, char* const argv[], char* const envp[]);

namespace {

constexpr int kSigterm = 15;
constexpr int kSigkill = 9;

std::mutex g_mutex;
std::set<jint> g_children;  // pids started here, until waited for

// The program being started and its arguments' log text, for the log line
// of a failure.
thread_local const char* t_program = "";
thread_local std::string t_arguments;

// The exec log lines' ", args: ..." suffix for argv[1..] ("" without
// arguments): each argument as a shell word (single-quoted unless plain,
// control bytes escaped, so one record stays one line), at most
// kExecLogArgumentBytes of argument text, cut at a UTF-8 character
// boundary and marked "... [truncated]". The child's stdin is never
// logged. (Same text as process.cc.)
constexpr size_t kExecLogArgumentBytes = 200;
std::string ExecLogArguments(const std::vector<std::string>& argv) {
  std::string text;
  for (size_t i = 1; i < argv.size() && text.size() <= kExecLogArgumentBytes; ++i) {
    const std::string& a = argv[i];
    if (i > 1) text += ' ';
    bool plain = !a.empty();
    for (unsigned char c : a) {
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            std::string_view("_@%+=:,./-").find(static_cast<char>(c)) != std::string_view::npos)) {
        plain = false;
        break;
      }
    }
    if (plain) {
      text += a;
      continue;
    }
    text += '\'';
    for (unsigned char c : a) {
      if (c == '\'') {
        text += "'\\''";
      } else if (c == '\n') {
        text += "\\n";
      } else if (c == '\r') {
        text += "\\r";
      } else if (c == '\t') {
        text += "\\t";
      } else if (c < 0x20 || c == 0x7f) {
        char escaped[8];
        snprintf(escaped, sizeof(escaped), "\\x%02x", c);
        text += escaped;
      } else {
        text += static_cast<char>(c);
      }
    }
    text += '\'';
  }
  if (text.empty()) return text;
  if (text.size() > kExecLogArgumentBytes) {
    size_t cut = kExecLogArgumentBytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xc0) == 0x80) --cut;
    text.resize(cut);
    text += "... [truncated]";
  }
  return ", args: " + text;
}

void ThrowIOException(JNIEnv* env, int error) {
  char message[512];
  snprintf(message, sizeof(message), "error=%d, %s", error, strerror(error));
  fprintf(stderr, "gesher: exec %s failed: %s%s\n", t_program, message, t_arguments.c_str());
  fflush(stderr);
  jclass c = env->FindClass("java/io/IOException");
  if (c != nullptr) env->ThrowNew(c, message);
}

std::string ByteString(JNIEnv* env, jbyteArray a) {
  if (a == nullptr) return std::string();
  jsize n = env->GetArrayLength(a);
  std::string s(static_cast<size_t>(n), '\0');
  env->GetByteArrayRegion(a, 0, n, reinterpret_cast<jbyte*>(s.data()));
  return s;
}

// `count` NUL-terminated strings packed in `block`.
std::vector<std::string> Strings(const std::string& block, int count) {
  std::vector<std::string> out;
  size_t pos = 0;
  for (int i = 0; i < count && pos <= block.size(); ++i) {
    size_t end = block.find('\0', pos);
    if (end == std::string::npos) end = block.size();
    out.push_back(block.substr(pos, end - pos));
    pos = end + 1;
  }
  return out;
}

// GESHER_TRACE_EXEC=1 adds the arguments themselves to the exec log lines.
bool TraceExecArguments() {
  static const bool trace = [] {
    const char* value = getenv("GESHER_TRACE_EXEC");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
  }();
  return trace;
}

// Java's exit status: the exit code, or 0x80 + the signal (Linux numbers;
// gesher-base's waitpid already translates the status word).
int JavaExitStatus(int status) {
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 0x80 + WTERMSIG(status);
  return 0;
}

jint JNICALL ForkAndExec(JNIEnv* env, jobject, jbyteArray prog, jbyteArray arg_block, jint argc,
                         jbyteArray env_block, jint envc, jbyteArray dir_bytes, jintArray std_fds,
                         jboolean redirect_error_stream) {
  std::string program = ByteString(env, prog);
  if (!program.empty() && program.back() == '\0') program.pop_back();
  t_program = program.c_str();
  std::vector<std::string> argv{program};
  for (std::string& a : Strings(ByteString(env, arg_block), argc)) argv.push_back(std::move(a));
  // Arguments can carry tokens or personal data and these logs are shared
  // in bug reports, so only their count is logged unless
  // GESHER_TRACE_EXEC is set.
  t_arguments = TraceExecArguments() ? ExecLogArguments(argv)
      : argv.size() > 1 ? ", " + std::to_string(argv.size() - 1) + " args" : std::string();
  std::string dir = ByteString(env, dir_bytes);
  if (!dir.empty() && dir.back() == '\0') dir.pop_back();
  std::vector<std::string> env_strings;
  if (env_block != nullptr) env_strings = Strings(ByteString(env, env_block), envc);

  jint fds[3];
  env->GetIntArrayRegion(std_fds, 0, 3, fds);

  // child_stdio[i]: the fd the child gets on i; parent_fds[i]: the pipe
  // end Java keeps (-1 when ProcessBuilder redirected i to a file/fd).
  int child_stdio[3] = {-1, -1, -1};
  int parent_fds[3] = {-1, -1, -1};
  auto close_quietly = [](int* fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
  };
  auto cleanup = [&] {
    for (int i = 0; i < 3; ++i) {
      if (fds[i] == -1) close_quietly(&child_stdio[i]);
      close_quietly(&parent_fds[i]);
    }
  };
  for (int i = 0; i < 3; ++i) {
    if (i == 2 && redirect_error_stream) continue;  // stderr goes where stdout goes
    if (fds[i] == -1) {
      int pipe_fds[2];
      if (pipe2(pipe_fds, O_CLOEXEC) < 0) {
        int e = errno;
        cleanup();
        return ThrowIOException(env, e), -1;
      }
      child_stdio[i] = i == 0 ? pipe_fds[0] : pipe_fds[1];
      parent_fds[i] = i == 0 ? pipe_fds[1] : pipe_fds[0];
    } else {
      child_stdio[i] = fds[i];
    }
  }
  if (redirect_error_stream) child_stdio[2] = child_stdio[1];

  // The exec-error pipe: CLOEXEC, so a successful exec closes it and the
  // parent reads EOF; a failed one writes the errno first.
  int error_pipe[2];
  if (pipe2(error_pipe, O_CLOEXEC) < 0) {
    int e = errno;
    cleanup();
    return ThrowIOException(env, e), -1;
  }

  std::vector<char*> c_argv;
  for (std::string& a : argv) c_argv.push_back(a.data());
  c_argv.push_back(nullptr);
  std::vector<char*> c_env;
  for (std::string& e : env_strings) c_env.push_back(e.data());
  c_env.push_back(nullptr);

  pid_t pid = fork();
  if (pid < 0) {
    int e = errno;
    close(error_pipe[0]);
    close(error_pipe[1]);
    cleanup();
    return ThrowIOException(env, e), -1;
  }
  if (pid == 0) {
    // Child: only async-signal-safe work until exec.
    close(error_pipe[0]);
    auto fail = [&]() {
      int e = errno;
      ssize_t ignored = write(error_pipe[1], &e, sizeof(e));
      (void)ignored;
      _exit(127);
    };
    for (int i = 0; i < 3; ++i) {
      if (child_stdio[i] != i && dup2(child_stdio[i], i) < 0) fail();
    }
    for (int i = 0; i < 3; ++i) {
      if (child_stdio[i] > 2) close(child_stdio[i]);
      if (parent_fds[i] > 2) close(parent_fds[i]);
    }
    if (dir_bytes != nullptr && chdir(dir.c_str()) < 0) fail();
    gesher_exec_guest(program.c_str(), c_argv.data(),
                      env_block != nullptr ? c_env.data() : nullptr);
    fail();
  }

  close(error_pipe[1]);
  for (int i = 0; i < 3; ++i) {
    if (fds[i] == -1) close_quietly(&child_stdio[i]);
  }
  int child_errno = 0;
  size_t got = 0;
  while (got < sizeof(child_errno)) {
    ssize_t n = read(error_pipe[0], reinterpret_cast<char*>(&child_errno) + got,
                     sizeof(child_errno) - got);
    if (n == 0) break;  // EOF: the exec succeeded
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    got += static_cast<size_t>(n);
  }
  close(error_pipe[0]);
  if (got == sizeof(child_errno)) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    cleanup();
    return ThrowIOException(env, child_errno), -1;
  }

  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_children.insert(static_cast<jint>(pid));
  }
  for (int i = 0; i < 3; ++i) {
    fds[i] = parent_fds[i];
    parent_fds[i] = -1;
  }
  env->SetIntArrayRegion(std_fds, 0, 3, fds);
  fprintf(stderr, "gesher: exec %s started as pid %d%s\n", program.c_str(),
          static_cast<int>(pid), t_arguments.c_str());
  fflush(stderr);
  return static_cast<jint>(pid);
}

jint JNICALL WaitForProcessExit(JNIEnv*, jobject, jint pid) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_children.find(pid) == g_children.end()) return 0;  // waitpid's ECHILD: the JDK answers 0
  }
  int status = 0;
  pid_t result;
  do {
    result = waitpid(pid, &status, 0);
  } while (result < 0 && errno == EINTR);
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_children.erase(pid);
  }
  int java_status = result > 0 ? JavaExitStatus(status) : 0;
  // One write of the formatted record, so it cannot interleave with
  // another writer's fragments on a shared log handle.
  char message[96];
  int length = snprintf(message, sizeof(message), "gesher: exec pid %d exited with status %d\n",
                        static_cast<int>(pid), java_status);
  if (length > 0 && static_cast<size_t>(length) < sizeof(message)) {
    ssize_t ignored = write(STDERR_FILENO, message, static_cast<size_t>(length));
    (void)ignored;
  }
  return java_status;
}

// Process.destroy(): SIGTERM through gesher-base's cross-process signal
// delivery, so a Gesher child runs its own SIGTERM handler.
void JNICALL DestroyProcess(JNIEnv*, jclass, jint pid) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_children.find(pid) == g_children.end()) return;
  }
  gesher_kill_other(pid, kSigterm);
}

// Process.destroyForcibly(): SIGKILL; the reaper sees 0x80 + 9 = 137.
void JNICALL DestroyProcessForcibly(JNIEnv*, jclass, jint pid) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_children.find(pid) == g_children.end()) return;
  }
  gesher_kill_other(pid, kSigkill);
}

void JNICALL InitIDs(JNIEnv*, jclass) {}

const JNINativeMethod kMethods[] = {
    {"destroyProcess", "(I)V", reinterpret_cast<void*>(&DestroyProcess)},
    {"destroyProcessForcibly", "(I)V", reinterpret_cast<void*>(&DestroyProcessForcibly)},
    {"forkAndExec", "([B[BI[BI[B[IZ)I", reinterpret_cast<void*>(&ForkAndExec)},
    {"waitForProcessExit", "(I)I", reinterpret_cast<void*>(&WaitForProcessExit)},
    {"initIDs", "()V", reinterpret_cast<void*>(&InitIDs)},
};

}  // namespace

// Called by ojluni's OnLoad.cpp, in place of UNIXProcess_md.c's.
extern "C" void register_java_lang_UNIXProcess(JNIEnv* env) {
  jniRegisterNativeMethods(env, "java/lang/UNIXProcess", kMethods, sizeof(kMethods) / sizeof(kMethods[0]));
}
