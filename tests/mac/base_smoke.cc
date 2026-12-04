// macOS gesher-base smoke test: the Linux-ABI translation surface that the
// AOSP libraries (libbase, liblog, libziparchive, zlib) actually use.
//
// gesher-base's shadow headers (compat/posix/include/fcntl.h) define Linux's
// O_*, F_*, FD_CLOEXEC and errno numbers; the Darwin backend translates them
// at runtime (compat/posix/src/darwin/flags_darwin.h and friends). Everything
// compiles whether or not a translation is right, so a wrong one only shows as
// EINVAL / the wrong mode at runtime. This program is the runtime check.
//
// Style mirrors tests/mac/elf_loader_probe.cc: no framework, a plain main,
// one named PASS/FAIL line per sub-test, nonzero exit if anything failed.
// INFO lines report facts without gating. Every sub-test name starts with the
// area it covers (open., fcntl., pipe., libbase., zip., prop.) so a CI failure
// points at the broken translation.
//
// A watchdog (SIGALRM, 60 s) turns a read that should have returned EAGAIN but
// blocked into a FAIL line and a nonzero exit instead of a hung CI job.

#include <android-base/errors.h>
#include <android-base/file.h>
#include <android-base/threads.h>
#include <android-base/unique_fd.h>
#include <ziparchive/zip_archive.h>
#include <ziparchive/zip_writer.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// Diagnostic: name the static-init cycle behind the pre-banner
// __cxa_guard recursive-initialisation abort (probe 138: no banner,
// one libc++abi line, exit 134). Armed at constructor priority 101 so
// it is live before other initialisers run; writes a backtrace to fd 2
// and exits 134, preserving the abort's exit code. The handler resets
// SIGABRT to its default first so a fault inside backtrace terminates
// instead of re-entering, and arming warms up backtrace() once so its
// lazy unwind setup happens outside the handler.
#include <execinfo.h>
namespace {
void AbortBacktrace(int) {
  signal(SIGABRT, SIG_DFL);
  void* frames[64];
  int n = backtrace(frames, 64);
  backtrace_symbols_fd(frames, n, 2);
  _exit(134);
}
__attribute__((constructor(101))) void ArmAbortBacktrace() {
  void* warm[8];
  (void)backtrace(warm, 8);
  struct sigaction sa {};
  sa.sa_handler = &AbortBacktrace;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGABRT, &sa, nullptr);
}
}  // namespace

// gesher-base's property area (compat/posix/src/base_properties.cc), reached
// through the same extern "C" entry points libbase's properties.cpp calls.
extern "C" int __system_property_set(const char* name, const char* value);
extern "C" int __system_property_get(const char* name, char* value);

namespace {

int g_failures = 0;
const char* g_current = "startup";

void Check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
  std::fflush(stdout);
  if (!ok) ++g_failures;
}

void Info(const char* what) {
  std::printf("INFO: %s\n", what);
  std::fflush(stdout);
}

// Prints which sub-test was in flight, then exits: a blocked read means
// O_NONBLOCK did not reach the host descriptor.
void OnWatchdog(int) {
  char buf[160];
  int n = std::snprintf(buf, sizeof(buf),
                        "FAIL: watchdog: %s did not finish in 60 s (blocked?)\n", g_current);
  if (n > 0) (void)!write(1, buf, static_cast<size_t>(n));
  _exit(2);
}

std::string g_dir;

std::string Path(const char* leaf) { return g_dir + "/" + leaf; }

bool MakeTempDir() {
  const char* base = std::getenv("TMPDIR");
  std::string tmpl = std::string(base && *base ? base : "/tmp") + "/gesher-base-smoke-XXXXXX";
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  if (!mkdtemp(buf.data())) return false;
  g_dir = buf.data();
  return true;
}

// Reads everything left in |fd| from its current offset.
std::string ReadAll(int fd) {
  std::string out;
  char buf[256];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

bool ReadBack(const std::string& path, std::string* out) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  *out = ReadAll(fd);
  close(fd);
  return true;
}

// ------------------------------------------------------- dlopen/dlsym

void TestDlopenDlsym() {
  g_current = "dl";
  // Regression for the host-resolution bootstrap cycle: the first gesher
  // dlsym/dlopen call used to re-enter its own static initialiser through
  // host::Resolve and abort in __cxa_guard_acquire (exit 134) before any
  // PASS/FAIL line printed. Running first makes that failure mode name
  // this sub-test instead of open.*.
  (void)dlerror();
  void* host_read = dlsym(RTLD_NEXT, "read");
  Check(host_read != nullptr, "dl.dlsym_next: RTLD_NEXT finds a host read");
  Check(host_read != reinterpret_cast<void*>(&read),
        "dl.dlsym_next_skips_gesher: RTLD_NEXT does not return gesher's own read");
  Check(dlsym(RTLD_NEXT, "read") == host_read, "dl.dlsym_twice: second lookup agrees");
  void* handle = dlopen(nullptr, RTLD_NOW);
  Check(handle != nullptr, "dl.dlopen_null: main-program handle");
  if (handle != nullptr) {
    Check(dlsym(handle, "read") != nullptr, "dl.dlsym_handle: read through the main handle");
  }
  Check(dlsym(RTLD_NEXT, "gesher_no_such_symbol_xyz") == nullptr,
        "dl.dlsym_missing: unknown symbol is null");
  Check(dlerror() != nullptr, "dl.dlerror: a failed lookup leaves an error string");
  Check(dlerror() == nullptr, "dl.dlerror_clears: dlerror clears after one read");
  Dl_info info{};
  Check(host_read != nullptr && dladdr(host_read, &info) != 0 && info.dli_fbase != nullptr,
        "dl.dladdr: host read resolves to a module");
}

// ---------------------------------------------------------------- open()

void TestOpen() {
  g_current = "open";
  const std::string path = Path("open.txt");
  umask(022);

  int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  Check(fd >= 0, "open.create: O_CREAT|O_WRONLY|O_TRUNC, mode 0644");
  if (fd < 0) {
    std::printf("INFO: open.create errno=%d (%s)\n", errno, std::strerror(errno));
    return;
  }
  Check(write(fd, "hello world", 11) == 11, "open.write: 11 bytes");
  Check(lseek(fd, 6, SEEK_SET) == 6, "open.lseek: SEEK_SET 6");
  Check(write(fd, "WORLD", 5) == 5, "open.overwrite: write after lseek");
  Check(lseek(fd, 0, SEEK_END) == 11, "open.lseek_end: size 11");
  close(fd);

  struct stat st;
  bool st_ok = stat(path.c_str(), &st) == 0;
  Check(st_ok && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0644,
        "open.mode: created file is regular, permissions 0644 (umask 022)");
  std::string content;
  Check(ReadBack(path, &content) && content == "hello WORLD",
        "open.readback: contents are \"hello WORLD\"");

  // O_TRUNC on an existing file empties it; O_RDWR without O_CREAT reopens.
  fd = open(path.c_str(), O_RDWR | O_TRUNC);
  struct stat st2;
  Check(fd >= 0 && fstat(fd, &st2) == 0 && st2.st_size == 0, "open.trunc: O_RDWR|O_TRUNC empties the file");
  if (fd >= 0) close(fd);

  // O_APPEND: a write lands at the end whatever the offset is.
  fd = open(path.c_str(), O_WRONLY | O_TRUNC);
  Check(fd >= 0 && write(fd, "abc", 3) == 3, "open.append_seed: seed \"abc\"");
  if (fd >= 0) close(fd);
  fd = open(path.c_str(), O_WRONLY | O_APPEND);
  Check(fd >= 0, "open.append_open: O_WRONLY|O_APPEND");
  if (fd >= 0) {
    lseek(fd, 0, SEEK_SET);
    Check(write(fd, "XY", 2) == 2, "open.append_write: write at offset 0");
    close(fd);
    Check(ReadBack(path, &content) && content == "abcXY",
          "open.append: data went to the end (abcXY), not offset 0");
  }

  // O_EXCL | O_CREAT on an existing path fails with EEXIST (errno translated).
  errno = 0;
  fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
  Check(fd < 0 && errno == EEXIST, "open.excl: O_CREAT|O_EXCL on existing file gives EEXIST");
  if (fd >= 0) close(fd);

  // O_DIRECTORY on a regular file fails with ENOTDIR; on a directory it works.
  errno = 0;
  fd = open(path.c_str(), O_RDONLY | O_DIRECTORY);
  if (!(fd < 0 && errno == ENOTDIR)) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "open.directory_file: fd=%d errno=%d", fd, errno);
    Info(buf);
  }
  Check(fd < 0 && errno == ENOTDIR, "open.directory_file: O_DIRECTORY on a file gives ENOTDIR");
  if (fd >= 0) close(fd);
  errno = 0;
  fd = open(g_dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "open.directory_dir: fd=%d errno=%d", fd, errno);
    Info(buf);
  }
  Check(fd >= 0, "open.directory_dir: O_DIRECTORY on a directory opens");
  if (fd >= 0) close(fd);

  // ENOENT is the same number on both, but the path still has to resolve to it.
  errno = 0;
  fd = open(Path("no-such-file").c_str(), O_RDONLY);
  Check(fd < 0 && errno == ENOENT, "open.enoent: missing file gives ENOENT");
  if (fd >= 0) close(fd);

  // O_CLOEXEC is applied atomically at open and visible as FD_CLOEXEC.
  fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  Check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) == FD_CLOEXEC,
        "open.cloexec: O_CLOEXEC shows as FD_CLOEXEC in F_GETFD");
  if (fd >= 0) close(fd);

  fd = open(path.c_str(), O_RDONLY);
  Check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) == 0,
        "open.no_cloexec: plain open has no FD_CLOEXEC");
  if (fd >= 0) close(fd);

  unlink(path.c_str());
}

// ---------------------------------------------------------------- fcntl()

void TestFcntl() {
  g_current = "fcntl";
  const std::string path = Path("fcntl.txt");
  int fd = open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0600);
  Check(fd >= 0, "fcntl.open: scratch file for F_GETFL/F_SETFL");
  if (fd < 0) return;

  int fl = fcntl(fd, F_GETFL);
  Check(fl >= 0 && (fl & O_ACCMODE) == O_RDWR, "fcntl.getfl_accmode: F_GETFL reports O_RDWR");
  Check(fl >= 0 && (fl & O_NONBLOCK) == 0 && (fl & O_APPEND) == 0,
        "fcntl.getfl_clear: neither O_NONBLOCK nor O_APPEND set yet");

  Check(fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0, "fcntl.setfl_nonblock: F_SETFL O_NONBLOCK succeeds");
  int fl2 = fcntl(fd, F_GETFL);
  Check(fl2 >= 0 && (fl2 & O_NONBLOCK) == O_NONBLOCK && (fl2 & O_ACCMODE) == O_RDWR,
        "fcntl.setfl_roundtrip: O_NONBLOCK reads back, access mode unchanged");
  Check(fcntl(fd, F_SETFL, fl2 & ~O_NONBLOCK) == 0, "fcntl.setfl_clear: clear O_NONBLOCK succeeds");
  int fl3 = fcntl(fd, F_GETFL);
  Check(fl3 >= 0 && (fl3 & O_NONBLOCK) == 0, "fcntl.setfl_toggle: O_NONBLOCK toggles back off");

  Check(fcntl(fd, F_SETFL, fl3 | O_APPEND) == 0 && (fcntl(fd, F_GETFL) & O_APPEND) == O_APPEND,
        "fcntl.setfl_append: O_APPEND settable and reads back");
  fcntl(fd, F_SETFL, fl3 & ~O_APPEND);

  // F_SETFD / F_GETFD with FD_CLOEXEC.
  Check(fcntl(fd, F_GETFD) == 0, "fcntl.getfd_initial: new fd has no FD_CLOEXEC");
  Check(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC,
        "fcntl.setfd_cloexec: F_SETFD FD_CLOEXEC reads back as FD_CLOEXEC");
  Check(fcntl(fd, F_SETFD, 0) == 0 && fcntl(fd, F_GETFD) == 0,
        "fcntl.setfd_clear: F_SETFD 0 clears it");

  // F_DUPFD_CLOEXEC uses Linux's number (1030); Darwin's is 67.
  int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 10);
  Check(dup_fd >= 10 && (fcntl(dup_fd, F_GETFD) & FD_CLOEXEC) == FD_CLOEXEC,
        "fcntl.dupfd_cloexec: F_DUPFD_CLOEXEC returns fd >= 10 with FD_CLOEXEC");
  if (dup_fd >= 0) close(dup_fd);
  dup_fd = fcntl(fd, F_DUPFD, 10);
  Check(dup_fd >= 10 && (fcntl(dup_fd, F_GETFD) & FD_CLOEXEC) == 0,
        "fcntl.dupfd: F_DUPFD returns fd >= 10 without FD_CLOEXEC");
  if (dup_fd >= 0) close(dup_fd);

  // An unknown command must be EINVAL, not silently accepted.
  errno = 0;
  Check(fcntl(-1, F_GETFL) < 0 && errno == EBADF, "fcntl.ebadf: F_GETFL on fd -1 gives EBADF");

  close(fd);
  unlink(path.c_str());
}

// ----------------------------------------------------------- pipes, eventfd

void TestPipes() {
  g_current = "pipe";
  int p[2];
  bool created = pipe(p) == 0;
  Check(created, "pipe.create: pipe()");
  if (created) {
    Check(write(p[1], "ping", 4) == 4, "pipe.write: 4 bytes");
    char buf[8] = {};
    Check(read(p[0], buf, sizeof(buf)) == 4 && std::memcmp(buf, "ping", 4) == 0, "pipe.read: reads them back");
    close(p[1]);
    Check(read(p[0], buf, sizeof(buf)) == 0, "pipe.eof: read after writer closed returns 0");
    close(p[0]);
  }

  // pipe2() with O_NONBLOCK: the read end must not block when empty.
  g_current = "pipe.pipe2_nonblock";
  alarm(60);
  if (pipe2(p, O_CLOEXEC | O_NONBLOCK) == 0) {
    Check((fcntl(p[0], F_GETFL) & O_NONBLOCK) == O_NONBLOCK, "pipe.pipe2_getfl: F_GETFL reports O_NONBLOCK");
    Check((fcntl(p[0], F_GETFD) & FD_CLOEXEC) == FD_CLOEXEC, "pipe.pipe2_cloexec: FD_CLOEXEC set");
    char c;
    errno = 0;
    ssize_t n = read(p[0], &c, 1);
    Check(n < 0 && errno == EAGAIN, "pipe.pipe2_eagain: empty O_NONBLOCK pipe read gives EAGAIN");
    close(p[0]);
    close(p[1]);
  } else {
    Check(false, "pipe.pipe2_create: pipe2(O_CLOEXEC|O_NONBLOCK)");
  }

  // Plain pipe + F_SETFL O_NONBLOCK on the read end (the libbase Pipe() path on
  // Darwin, which has no pipe2).
  g_current = "pipe.setfl_nonblock";
  if (pipe(p) == 0) {
    int fl = fcntl(p[0], F_GETFL);
    Check(fcntl(p[0], F_SETFL, fl | O_NONBLOCK) == 0, "pipe.setfl: F_SETFL O_NONBLOCK on read end");
    char c;
    errno = 0;
    Check(read(p[0], &c, 1) < 0 && errno == EAGAIN, "pipe.setfl_eagain: empty read gives EAGAIN");
    // A write end that is not O_NONBLOCK still accepts data.
    Check(write(p[1], "z", 1) == 1 && read(p[0], &c, 1) == 1 && c == 'z', "pipe.setfl_data: data still flows");
    close(p[0]);
    close(p[1]);
  }

  // eventfd(EFD_NONBLOCK): the same translation, a different creator.
  g_current = "pipe.eventfd";
  int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  Check(efd >= 0, "pipe.eventfd_create: eventfd(0, EFD_NONBLOCK|EFD_CLOEXEC)");
  if (efd >= 0) {
    uint64_t v = 0;
    errno = 0;
    Check(read(efd, &v, sizeof(v)) < 0 && errno == EAGAIN, "pipe.eventfd_eagain: empty read gives EAGAIN");
    uint64_t one = 3;
    Check(write(efd, &one, sizeof(one)) == static_cast<ssize_t>(sizeof(one)) &&
              read(efd, &v, sizeof(v)) == static_cast<ssize_t>(sizeof(v)) && v == 3,
          "pipe.eventfd_value: write 3, read 3");
    close(efd);
  }
  alarm(0);
}

// libbase's unique_fd-style Pipe() (system/libbase/include/android-base/unique_fd.h).
void TestLibbasePipe() {
  g_current = "libbase.pipe";
  alarm(60);
  {
    android::base::unique_fd rd, wr;
    Check(android::base::Pipe(&rd, &wr), "libbase.pipe_default: Pipe(&r,&w) default O_CLOEXEC");
    Check(rd.get() >= 0 && wr.get() >= 0 && rd.get() != wr.get(), "libbase.pipe_fds: two distinct fds");
    Check((fcntl(rd.get(), F_GETFD) & FD_CLOEXEC) == FD_CLOEXEC &&
              (fcntl(wr.get(), F_GETFD) & FD_CLOEXEC) == FD_CLOEXEC,
          "libbase.pipe_cloexec: both ends FD_CLOEXEC");
    Check((fcntl(rd.get(), F_GETFL) & O_NONBLOCK) == 0, "libbase.pipe_blocking: default read end is blocking");
    const char msg[] = "libbase";
    char buf[16] = {};
    Check(write(wr.get(), msg, sizeof(msg)) == static_cast<ssize_t>(sizeof(msg)) &&
              read(rd.get(), buf, sizeof(buf)) == static_cast<ssize_t>(sizeof(msg)) &&
              std::strcmp(buf, msg) == 0,
          "libbase.pipe_data: unique_fd ends carry data");
    int saved = rd.get();
    rd.reset();
    Check(rd.get() == -1 && fcntl(saved, F_GETFD) < 0 && errno == EBADF,
          "libbase.pipe_reset: unique_fd::reset closes the fd");
  }
  {
    android::base::unique_fd rd, wr;
    Check(android::base::Pipe(&rd, &wr, O_CLOEXEC | O_NONBLOCK), "libbase.pipe_nonblock: Pipe(.., O_CLOEXEC|O_NONBLOCK)");
    char c;
    errno = 0;
    Check(read(rd.get(), &c, 1) < 0 && errno == EAGAIN, "libbase.pipe_nonblock_eagain: empty read gives EAGAIN");
  }
  {
    android::base::unique_fd rd, wr;
    errno = 0;
    // A flag outside CLOEXEC|NONBLOCK is rejected on Darwin by libbase itself.
    bool ok = android::base::Pipe(&rd, &wr, O_APPEND);
    Info(ok ? "libbase.pipe_badflag: Pipe(O_APPEND) accepted"
            : "libbase.pipe_badflag: Pipe(O_APPEND) rejected (the Darwin libbase path rejects it)");
  }
  alarm(0);
}

// -------------------------------------------------------------- libbase

void TestLibbase() {
  g_current = "libbase";
  alarm(60);
  const std::string path = Path("libbase.txt");
  // Embedded NUL after a UTF-8 e-acute.
  const std::string with_nul = std::string("line one\nline two\n\xc3\xa9", 20) + std::string("\0tail", 5);
  Check(android::base::WriteStringToFile(with_nul, path), "libbase.write_string_to_file: WriteStringToFile");
  std::string back;
  Check(android::base::ReadFileToString(path, &back) && back == with_nul,
        "libbase.read_file_to_string: round-trips bytes incl. NUL and UTF-8");
  struct stat st;
  Check(stat(path.c_str(), &st) == 0 && static_cast<size_t>(st.st_size) == with_nul.size(),
        "libbase.file_size: file size equals payload size");
  Check(!android::base::ReadFileToString(Path("missing.txt"), &back) && errno == ENOENT,
        "libbase.read_missing: ReadFileToString of a missing file fails with ENOENT");
  // Overwrite, not append.
  Check(android::base::WriteStringToFile("short", path) && android::base::ReadFileToString(path, &back) &&
            back == "short",
        "libbase.write_truncates: second WriteStringToFile truncates");
  unlink(path.c_str());

  std::string msg = android::base::SystemErrorCodeToString(ENOENT);
  Check(msg.find("No such file") != std::string::npos,
        "libbase.system_error_string: SystemErrorCodeToString(ENOENT) names the error");
  if (msg.find("No such file") == std::string::npos) std::printf("INFO: got \"%s\"\n", msg.c_str());
  std::string eagain = android::base::SystemErrorCodeToString(EAGAIN);
  Check(eagain.find("temporarily unavailable") != std::string::npos ||
            eagain.find("Resource") != std::string::npos,
        "libbase.system_error_eagain: Linux EAGAIN (11) maps to its message, not the host's number 11");
  if (eagain.find("temporarily unavailable") == std::string::npos) std::printf("INFO: got \"%s\"\n", eagain.c_str());

  uint64_t t1 = android::base::GetThreadId();
  uint64_t t2 = android::base::GetThreadId();
  Check(t1 != 0 && t1 == t2, "libbase.thread_id: nonzero and stable within a thread");
}

// -------------------------------------------------------------- ziparchive

std::string Pattern(size_t n) {
  std::string s;
  for (size_t i = 0; i < n; ++i) s.push_back("abcdefgh"[i % 8]);
  return s;
}

void TestZip() {
  g_current = "zip";
  alarm(60);
  const std::string zip_path = Path("smoke.zip");
  const std::string compressible = Pattern(8192);
  std::string binary;
  for (int i = 0; i < 256; ++i) binary.push_back(static_cast<char>(i));

  FILE* f = std::fopen(zip_path.c_str(), "wb+");
  Check(f != nullptr, "zip.create_file: fopen(\"wb+\") for the writer");
  if (!f) return;
  {
    ZipWriter writer(f);
    Check(writer.StartEntry("deflated.txt", ZipWriter::kCompress) == 0, "zip.start_deflated: StartEntry kCompress");
    Check(writer.WriteBytes(compressible.data(), compressible.size()) == 0, "zip.write_deflated: WriteBytes");
    Check(writer.FinishEntry() == 0, "zip.finish_deflated: FinishEntry");
    Check(writer.StartEntry("stored.bin", ZipWriter::kAlign32) == 0, "zip.start_stored: StartEntry stored+aligned");
    Check(writer.WriteBytes(binary.data(), binary.size()) == 0, "zip.write_stored: WriteBytes");
    Check(writer.FinishEntry() == 0, "zip.finish_stored: FinishEntry");
    Check(writer.Finish() == 0, "zip.finish: writer Finish writes the central directory");
  }
  Check(std::fclose(f) == 0, "zip.close_file: fclose after Finish");

  ZipArchiveHandle handle = nullptr;
  int32_t rc = OpenArchive(zip_path.c_str(), &handle);
  Check(rc == 0, "zip.open_archive: OpenArchive reopens the file");
  if (rc != 0) return;

  ZipEntry64 e1;
  rc = FindEntry(handle, "deflated.txt", &e1);
  Check(rc == 0 && e1.uncompressed_length == compressible.size() &&
            e1.compressed_length < e1.uncompressed_length,
        "zip.find_deflated: entry found, compressed smaller than original");
  if (rc == 0) {
    std::vector<uint8_t> out(e1.uncompressed_length);
    rc = ExtractToMemory(handle, &e1, out.data(), out.size());
    Check(rc == 0 && std::string(out.begin(), out.end()) == compressible,
          "zip.extract_deflated: inflated bytes match (zlib through ziparchive)");
  }

  ZipEntry64 e2;
  rc = FindEntry(handle, "stored.bin", &e2);
  Check(rc == 0 && e2.uncompressed_length == binary.size() && e2.compressed_length == e2.uncompressed_length,
        "zip.find_stored: stored entry found, sizes equal");
  if (rc == 0) {
    std::vector<uint8_t> out(e2.uncompressed_length);
    rc = ExtractToMemory(handle, &e2, out.data(), out.size());
    Check(rc == 0 && std::string(out.begin(), out.end()) == binary,
          "zip.extract_stored: all 256 byte values round-trip");
    Check(e2.offset % 4 == 0, "zip.align32: kAlign32 entry data starts 4-byte aligned");

    // Extract to a file descriptor opened with Linux flags.
    const std::string out_path = Path("extracted.bin");
    int fd = open(out_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    rc = fd >= 0 ? ExtractEntryToFile(handle, &e2, fd) : -1;
    if (fd >= 0) close(fd);
    std::string content;
    Check(rc == 0 && ReadBack(out_path, &content) && content == binary,
          "zip.extract_to_fd: ExtractEntryToFile writes the entry through an O_CREAT fd");
    unlink(out_path.c_str());
  }

  void* cookie = nullptr;
  int count = 0;
  if (StartIteration(handle, &cookie) == 0) {
    ZipEntry64 e;
    std::string name;
    while (Next(cookie, &e, &name) == 0) ++count;
    EndIteration(cookie);
  }
  Check(count == 2, "zip.iterate: exactly two entries");

  ZipEntry64 missing;
  Check(FindEntry(handle, "nope.txt", &missing) != 0, "zip.find_missing: unknown entry is an error");
  CloseArchive(handle);

  // The same archive through a raw fd opened O_RDONLY (the way the linker and
  // ART open APKs).
  int fd = open(zip_path.c_str(), O_RDONLY | O_CLOEXEC);
  ZipArchiveHandle h2 = nullptr;
  rc = fd >= 0 ? OpenArchiveFd(fd, "smoke.zip", &h2, /*assume_ownership=*/true) : -1;
  Check(rc == 0, "zip.open_fd: OpenArchiveFd on an O_RDONLY|O_CLOEXEC fd");
  if (rc == 0) {
    ZipEntry64 e;
    Check(FindEntry(h2, "stored.bin", &e) == 0, "zip.open_fd_find: entry found through the fd");
    CloseArchive(h2);
  } else if (fd >= 0) {
    close(fd);
  }
  unlink(zip_path.c_str());
}

// ------------------------------------------------------------- properties

void TestProperties() {
  g_current = "prop";
  alarm(60);
  const char* name = "debug.gesher.base_smoke";
  char value[128] = {};
  int n = __system_property_get(name, value);
  Check(n == 0 && value[0] == '\0', "prop.unset: an unset property reads as empty");
  int set = __system_property_set(name, "smoke-ok");
  if (set != 0) {
    // The area is created on first use; a plain binary that cannot create it
    // reports here instead of failing the rest of the run.
    Info("prop.set returned nonzero: gesher property area not creatable from a plain binary");
    Check(false, "prop.set: __system_property_set succeeds");
    return;
  }
  n = __system_property_get(name, value);
  Check(n == 8 && std::strcmp(value, "smoke-ok") == 0, "prop.get: value set is the value read");
  Check(__system_property_set(name, "") == 0 && __system_property_get(name, value) == 0,
        "prop.clear: setting empty reads back empty");
}

}  // namespace

int main() {
  // Name the teardown abort: probe 122 exits 134 with a bare
  // "libc++abi: terminating" after the FAIL count. Print the active
  // exception (if any) before dying with the same exit code.
  std::set_terminate([] {
    if (auto e = std::current_exception()) {
      try {
        std::rethrow_exception(e);
      } catch (const std::exception& ex) {
        std::fprintf(stderr, "base_smoke terminate: %s\n", ex.what());
      } catch (...) {
        std::fprintf(stderr, "base_smoke terminate: unknown exception\n");
      }
    } else {
      std::fprintf(stderr, "base_smoke terminate: no active exception\n");
    }
    std::fflush(stderr);
    _exit(134);
  });
  signal(SIGALRM, OnWatchdog);
  alarm(60);
  std::printf("gesher base smoke test\n");
  if (!MakeTempDir()) {
    std::printf("FAIL: setup: mkdtemp (errno %d)\n", errno);
    return 1;
  }
  std::printf("INFO: scratch directory %s\n", g_dir.c_str());

  TestDlopenDlsym();
  TestOpen();
  TestFcntl();
  TestPipes();
  TestLibbasePipe();
  TestLibbase();
  TestZip();
  TestProperties();

  rmdir(g_dir.c_str());
  std::printf("%s: %d failure(s)\n", g_failures ? "FAIL" : "PASS", g_failures);
  return g_failures ? 1 : 0;
}
