/* Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
/* Resource limits and reaped children's usage (roadmap N38,
 * docs/resource-limits.md), through public libc calls only: the same source
 * runs natively on Linux (the reference, .github/workflows/exec.yml) and as
 * NDK x86-64 and arm64 programs in gesher-exec on Windows
 * (tests/windows/tracks/42-exec.ps1).
 *
 *   resource-limits <actual-self-path> <writable-directory>
 *
 * Children it starts: "--burn <ms>" uses that much CPU time and exits 0;
 * "--cpu-limit" sets RLIMIT_CPU to 1 s soft / 2 s hard, writes "X" for each
 * SIGXCPU and uses CPU time until the hard limit's SIGKILL ends it. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/times.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

static int failed;

static void check(int okay, const char* name) {
  printf("%s  resource limits: %s\n", okay ? "PASS" : "FAIL", name);
  fflush(stdout);
  if (!okay) ++failed;
}

static void checkf(int okay, const char* format, long long a, long long b) {
  char name[256];
  snprintf(name, sizeof(name), format, a, b);
  check(okay, name);
}

static long long usec(struct timeval tv) { return (long long)tv.tv_sec * 1000000 + tv.tv_usec; }

static long long cpu_usec(int who) {
  struct rusage ru;
  if (getrusage(who, &ru) != 0) return -1;
  return usec(ru.ru_utime) + usec(ru.ru_stime);
}

/* Uses CPU time (a system call now and then, where signals are taken). */
static void burn_until(long long target_usec) {
  volatile uint64_t sink = 1;
  for (;;) {
    for (int i = 0; i < 200000; ++i) sink = sink * 6364136223846793005ULL + 1442695040888963407ULL;
    if (target_usec >= 0 && cpu_usec(RUSAGE_SELF) >= target_usec) return;
  }
}

static volatile sig_atomic_t xcpu_count;
static void on_xcpu(int sig) {
  (void)sig;
  ++xcpu_count;
  (void)!write(1, "X", 1);
}

static int cpu_limit_child(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_xcpu;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGXCPU, &sa, NULL) != 0) return 3;
  struct rlimit cpu = {1, 2};
  if (setrlimit(RLIMIT_CPU, &cpu) != 0) return 4;
  burn_until(-1);  /* until the hard limit's SIGKILL */
  return 5;
}

static pid_t spawn_self(const char* self, char* const args[], int stdout_fd) {
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  if (stdout_fd >= 0) posix_spawn_file_actions_adddup2(&actions, stdout_fd, 1);
  pid_t pid = -1;
  int result = posix_spawn(&pid, self, &actions, NULL, args, environ);
  posix_spawn_file_actions_destroy(&actions);
  return result == 0 ? pid : -1;
}

/* --- RLIMIT_NOFILE ---------------------------------------------------------- */

static void test_nofile(const char* dir) {
  struct rlimit saved;
  if (getrlimit(RLIMIT_NOFILE, &saved) != 0) { check(0, "getrlimit(RLIMIT_NOFILE)"); return; }
  int probe = open("/dev/null", O_RDONLY);
  check(probe >= 0, "open /dev/null finds the lowest free descriptor");
  if (probe < 0) return;
  close(probe);
  const int lowest = probe;
  struct rlimit lowered = {(rlim_t)lowest + 2, saved.rlim_max};
  check(setrlimit(RLIMIT_NOFILE, &lowered) == 0, "lower RLIMIT_NOFILE to two free descriptors");
  int a = open("/dev/null", O_RDONLY);
  int b = open("/dev/null", O_RDONLY);
  check(a == lowest && b == lowest + 1, "the two descriptors below the limit open");

  errno = 0;
  int c = open("/dev/null", O_RDONLY);
  checkf(c == -1 && errno == EMFILE, "open past the limit fails with EMFILE (got %lld, errno %lld)", c, errno);
  char path[512];
  snprintf(path, sizeof(path), "%s/nofile-created", dir);
  unlink(path);
  errno = 0;
  c = open(path, O_CREAT | O_WRONLY, 0600);
  int error = errno;
  int created = access(path, F_OK) == 0;
  checkf(c == -1 && error == EMFILE && !created,
         "open(O_CREAT) past the limit fails with EMFILE and creates nothing (errno %lld, created %lld)",
         error, created);
  int fds[2] = {-1, -1};
  errno = 0;
  c = pipe(fds);
  error = errno;
  checkf(c == -1 && error == EMFILE, "pipe past the limit fails with EMFILE (got %lld, errno %lld)", c, error);
  errno = 0;
  c = socket(AF_UNIX, SOCK_STREAM, 0);
  checkf(c == -1 && errno == EMFILE, "socket past the limit fails with EMFILE (got %lld, errno %lld)", c, errno);
  errno = 0;
  c = dup(a);
  checkf(c == -1 && errno == EMFILE, "dup past the limit fails with EMFILE (got %lld, errno %lld)", c, errno);
  errno = 0;
  c = fcntl(a, F_DUPFD, 0);
  checkf(c == -1 && errno == EMFILE, "F_DUPFD with none free fails with EMFILE (got %lld, errno %lld)", c, errno);
  errno = 0;
  c = fcntl(a, F_DUPFD, lowest + 2);
  checkf(c == -1 && errno == EINVAL, "F_DUPFD from the limit fails with EINVAL (got %lld, errno %lld)", c, errno);
  errno = 0;
  c = dup2(a, lowest + 2);
  checkf(c == -1 && errno == EBADF, "dup2 to the limit fails with EBADF (got %lld, errno %lld)", c, errno);
  check(dup2(a, a) == a, "dup2 of a descriptor onto itself still succeeds");

  close(b);
  c = dup(a);
  checkf(c == lowest + 1, "a freed descriptor below the limit is reused (got %lld, want %lld)", c, lowest + 1);
  if (c >= 0) close(c);
  close(a);
  check(setrlimit(RLIMIT_NOFILE, &saved) == 0, "restore RLIMIT_NOFILE");
  int fds_again[2] = {-1, -1};
  check(pipe(fds_again) == 0, "pipe succeeds again under the restored limit");
  if (fds_again[0] >= 0) { close(fds_again[0]); close(fds_again[1]); }
}

/* --- RLIMIT_FSIZE ------------------------------------------------------------ */

static volatile sig_atomic_t xfsz_count;
static void on_xfsz(int sig) { (void)sig; ++xfsz_count; }

static void test_fsize(const char* dir) {
  char path[512];
  snprintf(path, sizeof(path), "%s/fsize-limit.bin", dir);
  int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
  check(fd >= 0, "create the file-size test file");
  if (fd < 0) return;
  struct sigaction sa, old;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_xfsz;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGXFSZ, &sa, &old);
  struct rlimit saved;
  getrlimit(RLIMIT_FSIZE, &saved);
  struct rlimit lowered = {4096, saved.rlim_max};
  check(setrlimit(RLIMIT_FSIZE, &lowered) == 0, "lower RLIMIT_FSIZE to 4096 bytes");
  static char buffer[8192];
  memset(buffer, 'g', sizeof(buffer));

  ssize_t n = write(fd, buffer, 4000);
  checkf(n == 4000 && xfsz_count == 0, "a write below the limit is whole (%lld bytes, %lld SIGXFSZ)", n, xfsz_count);
  n = write(fd, buffer, 200);
  checkf(n == 96 && xfsz_count == 0, "a write crossing the limit is short (%lld bytes, %lld SIGXFSZ)", n, xfsz_count);
  errno = 0;
  n = write(fd, buffer, 10);
  int error = errno;
  checkf(n == -1 && error == EFBIG, "a write at the limit fails with EFBIG (got %lld, errno %lld)", n, error);
  checkf(xfsz_count == 1, "... and raises SIGXFSZ (%lld)%.0lld", xfsz_count, 0);
  n = write(fd, buffer, 0);
  checkf(n == 0 && xfsz_count == 1, "an empty write at the limit succeeds (%lld, %lld SIGXFSZ)", n, xfsz_count);
  errno = 0;
  n = pwrite(fd, buffer, 10, 8192);
  error = errno;
  checkf(n == -1 && error == EFBIG && xfsz_count == 2, "pwrite past the limit fails with EFBIG (errno %lld, %lld SIGXFSZ)",
         error, xfsz_count);
  n = pwrite(fd, buffer, 10, 100);
  checkf(n == 10, "pwrite below the limit succeeds (%lld)%.0lld", n, 0);
  lseek(fd, 4090, SEEK_SET);
  struct iovec iov[2] = {{buffer, 8}, {buffer, 8}};
  n = writev(fd, iov, 2);
  checkf(n == 6, "writev crossing the limit is short (%lld, want %lld)", n, 6);
  errno = 0;
  int r = ftruncate(fd, 8192);
  error = errno;
  checkf(r == -1 && error == EFBIG && xfsz_count == 3,
         "ftruncate growing past the limit fails with EFBIG (errno %lld, %lld SIGXFSZ)", error, xfsz_count);
  checkf(ftruncate(fd, 1000) == 0, "ftruncate shrinking the file succeeds%.0lld%.0lld", 0, 0);
  r = posix_fallocate(fd, 0, 8192);
  checkf(r == EFBIG && xfsz_count == 4, "posix_fallocate past the limit returns EFBIG (%lld, %lld SIGXFSZ)", r,
         xfsz_count);

  signal(SIGXFSZ, SIG_IGN);
  lseek(fd, 5000, SEEK_SET);
  errno = 0;
  n = write(fd, buffer, 10);
  error = errno;
  checkf(n == -1 && error == EFBIG, "with SIGXFSZ ignored the write still fails with EFBIG (%lld, errno %lld)", n, error);

  /* O_APPEND: the limit applies at the end of the file, wherever the offset is. */
  char append_path[512];
  snprintf(append_path, sizeof(append_path), "%s/fsize-append.bin", dir);
  int afd = open(append_path, O_CREAT | O_TRUNC | O_WRONLY | O_APPEND, 0600);
  check(afd >= 0, "create the O_APPEND test file");
  if (afd >= 0) {
    n = write(afd, buffer, 4000);
    ssize_t crossing = write(afd, buffer, 200);
    errno = 0;
    ssize_t past = write(afd, buffer, 10);
    error = errno;
    checkf(n == 4000 && crossing == 96, "O_APPEND writes stop at the limit (%lld, then %lld bytes)", n, crossing);
    checkf(past == -1 && error == EFBIG, "an O_APPEND write at the limit fails with EFBIG (%lld, errno %lld)", past,
           error);
    close(afd);
    unlink(append_path);
  }

  check(setrlimit(RLIMIT_FSIZE, &saved) == 0, "restore RLIMIT_FSIZE");
  n = write(fd, buffer, 10);
  struct stat st;
  fstat(fd, &st);
  checkf(n == 10 && st.st_size == 5010, "the write succeeds under the restored limit (%lld bytes, size %lld)", n,
         (long long)st.st_size);
  sigaction(SIGXFSZ, &old, NULL);
  close(fd);
  unlink(path);
}

/* --- hard limits --------------------------------------------------------------- */

/* Without CAP_SYS_RESOURCE a lowered hard limit cannot be raised again
 * (RLIMIT_RTTIME: nothing here runs with a realtime policy). */
static void test_hard_limits(void) {
  struct rlimit lowered = {1000000, 1000000};
  check(setrlimit(RLIMIT_RTTIME, &lowered) == 0, "lower the RLIMIT_RTTIME hard limit");
  struct rlimit raised = {1000000, 2000000};
  errno = 0;
  int r = setrlimit(RLIMIT_RTTIME, &raised);
  int error = errno;
  checkf(r == -1 && error == EPERM, "raising a hard limit fails with EPERM (%lld, errno %lld)", r, error);
  struct rlimit inverted = {2000000, 1000000};
  errno = 0;
  r = setrlimit(RLIMIT_RTTIME, &inverted);
  error = errno;
  checkf(r == -1 && error == EINVAL, "a soft limit above the hard limit fails with EINVAL (%lld, errno %lld)", r,
         error);
  struct rlimit got;
  getrlimit(RLIMIT_RTTIME, &got);
  checkf(got.rlim_cur == 1000000 && got.rlim_max == 1000000, "the refused changes leave the limit (%lld/%lld)",
         (long long)got.rlim_cur, (long long)got.rlim_max);
}

/* --- RLIMIT_AS / RLIMIT_DATA ------------------------------------------------- */

static void test_memory(int resource, const char* name) {
  const size_t big = (size_t)3 << 29;   /* 1.5 GiB */
  const size_t small = (size_t)1 << 20; /* 1 MiB */
  char label[160];
  struct rlimit saved;
  getrlimit(resource, &saved);
  void* p = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  snprintf(label, sizeof(label), "%s: a 1.5 GiB private mapping succeeds without a limit", name);
  check(p != MAP_FAILED, label);
  if (p != MAP_FAILED) munmap(p, big);

  struct rlimit lowered = {(rlim_t)1 << 30, saved.rlim_max};
  snprintf(label, sizeof(label), "%s: lower the limit to 1 GiB", name);
  check(setrlimit(resource, &lowered) == 0, label);
  errno = 0;
  p = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int error = errno;
  if (p != MAP_FAILED) munmap(p, big);
  void* q = mmap(NULL, small, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (q != MAP_FAILED) {
    memset(q, 1, small);
    munmap(q, small);
  }
  struct rlimit got;
  getrlimit(resource, &got);
  /* Restore before reporting: nothing else in the process should meet it. */
  int restored = setrlimit(resource, &saved) == 0;
  snprintf(label, sizeof(label), "%s: a 1.5 GiB mapping past the limit fails with ENOMEM (errno %d)", name, error);
  check(p == MAP_FAILED && error == ENOMEM, label);
  snprintf(label, sizeof(label), "%s: a 1 MiB mapping within the limit succeeds", name);
  check(q != MAP_FAILED, label);
  snprintf(label, sizeof(label), "%s: getrlimit reports the lowered limit", name);
  check(got.rlim_cur == lowered.rlim_cur, label);
  snprintf(label, sizeof(label), "%s: restore the limit", name);
  check(restored, label);
  p = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  snprintf(label, sizeof(label), "%s: the 1.5 GiB mapping succeeds again", name);
  check(p != MAP_FAILED, label);
  if (p != MAP_FAILED) munmap(p, big);
}

/* --- reaped children's usage and RLIMIT_CPU ---------------------------------- */

static void test_children(const char* self) {
  long long before = cpu_usec(RUSAGE_CHILDREN);
  checkf(before >= 0, "getrusage(RUSAGE_CHILDREN) succeeds (%lld us)%.0lld", before, 0);
  char* burn400[] = {(char*)self, "--burn", "400", NULL};
  pid_t pid = spawn_self(self, burn400, -1);
  int status = 0;
  check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "a child that uses 400 ms of CPU time is reaped with waitpid");
  long long after = cpu_usec(RUSAGE_CHILDREN);
  checkf(after - before >= 350000, "RUSAGE_CHILDREN grows by the reaped child's CPU time (%lld us, want >= %lld)",
         after - before, 350000);
  struct rusage children;
  getrusage(RUSAGE_CHILDREN, &children);
  checkf(children.ru_maxrss > 0, "RUSAGE_CHILDREN reports the child's peak RSS (%lld KiB)%.0lld",
         (long long)children.ru_maxrss, 0);

  char* burn300[] = {(char*)self, "--burn", "300", NULL};
  pid = spawn_self(self, burn300, -1);
  struct rusage ru;
  memset(&ru, 0, sizeof(ru));
  check(pid > 0 && wait4(pid, &status, 0, &ru) == pid && WIFEXITED(status), "wait4 reaps a second child");
  long long waited = usec(ru.ru_utime) + usec(ru.ru_stime);
  checkf(waited >= 250000, "wait4 reports that child's CPU time (%lld us, want >= %lld)", waited, 250000);
  long long total = cpu_usec(RUSAGE_CHILDREN);
  checkf(total - after >= waited - 1000, "RUSAGE_CHILDREN accumulates it too (%lld us, wait4 %lld us)", total - after,
         waited);
  struct tms t;
  times(&t);
  long ticks = sysconf(_SC_CLK_TCK);
  long long child_ticks = (long long)t.tms_cutime + t.tms_cstime;
  checkf(child_ticks * 1000000 / ticks >= total - before - 2 * 1000000 / ticks,
         "times() reports the children's CPU time (%lld ticks, %lld us)", child_ticks, total - before);

  /* RLIMIT_CPU in a child: SIGXCPU at the soft limit, SIGKILL at the hard. */
  int out[2];
  if (pipe(out) != 0) { check(0, "pipe for the RLIMIT_CPU child"); return; }
  char* cpu[] = {(char*)self, "--cpu-limit", NULL};
  pid = spawn_self(self, cpu, out[1]);
  close(out[1]);
  char seen[64];
  size_t length = 0;
  ssize_t got;
  while ((got = read(out[0], seen + length, sizeof(seen) - 1 - length)) > 0) {
    length += (size_t)got;
    if (length == sizeof(seen) - 1) break;
  }
  seen[length] = 0;
  close(out[0]);
  memset(&ru, 0, sizeof(ru));
  int reaped = pid > 0 && wait4(pid, &status, 0, &ru) == pid;
  checkf(reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
         "the RLIMIT_CPU child is killed by SIGKILL at the hard limit (status %#llx)%.0lld", status, 0);
  int xcpu = 0;
  for (size_t i = 0; i < length; ++i) xcpu += seen[i] == 'X';
  checkf(xcpu >= 1, "it received SIGXCPU at the soft limit first (%lld)%.0lld", xcpu, 0);
  long long used = usec(ru.ru_utime) + usec(ru.ru_stime);
  checkf(used >= 1900000 && used < 10000000, "it used about 2 s of CPU time (%lld us)%.0lld", used, 0);
}

int main(int argc, char** argv) {
  if (argc == 3 && strcmp(argv[1], "--burn") == 0) {
    burn_until(cpu_usec(RUSAGE_SELF) + atoll(argv[2]) * 1000);
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--cpu-limit") == 0) return cpu_limit_child();
  if (argc != 3) {
    fprintf(stderr, "usage: resource-limits <actual-self-path> <writable-directory>\n");
    return 2;
  }
#if defined(__aarch64__)
  puts("resource limits ABI: arm64-v8a");
#elif defined(__x86_64__)
  puts("resource limits ABI: x86_64");
#endif
  test_nofile(argv[2]);
  test_fsize(argv[2]);
  test_hard_limits();
  test_memory(RLIMIT_AS, "RLIMIT_AS");
  test_memory(RLIMIT_DATA, "RLIMIT_DATA");
  test_children(argv[1]);
  printf("resource limits: %d failures\n", failed);
  return failed == 0 ? 0 : 1;
}
