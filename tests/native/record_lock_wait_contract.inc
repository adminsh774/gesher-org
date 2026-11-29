// Blocking POSIX record locks (roadmap N36): F_SETLKW and F_OFD_SETLKW.
// Shared by tests/native/record_lock_wait_test.c (an x86-64 Android library on
// Gesher, through the bionic shim's fcntl) and the Linux reference
// (tools/test_record_lock_wait_reference.py compiles it natively). Every
// assertion holds on Linux, except where RECORD_LOCK_FIFO marks Gesher's
// stronger arrival-order guarantee (Linux wakes all waiters and they race).
//
// The includer defines check(name, ok). Cross-process cases run as two roles
// (record_lock_role) that the includer starts as separate processes sharing
// a directory: Linux's reference forks, Gesher's track starts two loaders.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void lock_sleep_ms(int ms) {
  struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&t, NULL);
}

static int lock_range(int fd, int command, short type, off_t start, off_t length) {
  struct flock request;
  memset(&request, 0, sizeof(request));
  request.l_type = type;
  request.l_whence = SEEK_SET;
  request.l_start = start;
  request.l_len = length;
  return fcntl(fd, command, &request);
}

// The type of the first lock another owner holds over the range (F_UNLCK if none).
static int lock_query(int fd, int command, short type, off_t start, off_t length, pid_t* pid) {
  struct flock request;
  memset(&request, 0, sizeof(request));
  request.l_type = type;
  request.l_whence = SEEK_SET;
  request.l_start = start;
  request.l_len = length;
  if (fcntl(fd, command, &request) != 0) return -1;
  if (pid != NULL) *pid = request.l_pid;
  return request.l_type;
}

struct lock_waiter {
  int fd, command;
  short type;
  off_t start, length;
  volatile int state;  // 0 not started, 1 waiting, 2 returned
  int result, error;
  struct timespec returned;
};

static void* lock_waiter_main(void* raw) {
  struct lock_waiter* w = (struct lock_waiter*)raw;
  __atomic_store_n(&w->state, 1, __ATOMIC_SEQ_CST);
  w->result = lock_range(w->fd, w->command, w->type, w->start, w->length);
  w->error = errno;
  clock_gettime(CLOCK_MONOTONIC, &w->returned);
  __atomic_store_n(&w->state, 2, __ATOMIC_SEQ_CST);
  return NULL;
}

static int lock_start(pthread_t* thread, struct lock_waiter* w, int fd, int command, short type,
                      off_t start, off_t length) {
  memset(w, 0, sizeof(*w));
  w->fd = fd;
  w->command = command;
  w->type = type;
  w->start = start;
  w->length = length;
  if (pthread_create(thread, NULL, lock_waiter_main, w) != 0) return 0;
  while (__atomic_load_n(&w->state, __ATOMIC_SEQ_CST) == 0) lock_sleep_ms(1);
  lock_sleep_ms(200);  // well inside the blocking call
  return 1;
}

static int lock_returned(struct lock_waiter* w) { return __atomic_load_n(&w->state, __ATOMIC_SEQ_CST) == 2; }

static int lock_wait_return(struct lock_waiter* w, int ms) {
  for (int i = 0; i < ms && !lock_returned(w); ++i) lock_sleep_ms(1);
  return lock_returned(w);
}

static int lock_open_fixture(char* path, size_t size) {
  snprintf(path, size, "gesher-recordwait-%d-XXXXXX", (int)getpid());
  int fd = mkstemp(path);
  if (fd >= 0 && write(fd, "0123456789abcdef", 16) != 16) {
    close(fd);
    return -1;
  }
  return fd;
}

static void lock_ofd_wakeups(void) {
  char path[64];
  int a = lock_open_fixture(path, sizeof(path));
  int b = open(path, O_RDWR), c = open(path, O_RDWR), ro = open(path, O_RDONLY);
  check("OFD: three independent descriptions of a file", a >= 0 && b >= 0 && c >= 0 && ro >= 0);
  pthread_t thread;
  struct lock_waiter w;

  check("OFD: a write lock is taken without waiting", lock_range(a, F_OFD_SETLKW, F_WRLCK, 0, 10) == 0);
  check("a conflicting F_OFD_SETLKW waits", lock_start(&thread, &w, b, F_OFD_SETLKW, F_WRLCK, 5, 10) &&
                                                 !lock_returned(&w));
  check("the holder's unlock wakes it", lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 10) == 0 &&
                                            lock_wait_return(&w, 3000) && w.result == 0);
  pthread_join(thread, NULL);
  check("and it holds the range now", lock_query(a, F_OFD_GETLK, F_RDLCK, 5, 1, NULL) == F_WRLCK);
  check("a non-overlapping request does not wait", lock_range(a, F_OFD_SETLKW, F_WRLCK, 0, 5) == 0);
  check("read locks share", lock_range(c, F_OFD_SETLK, F_UNLCK, 0, 0) == 0 &&
                                lock_range(b, F_OFD_SETLK, F_UNLCK, 0, 0) == 0 &&
                                lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 0) == 0 &&
                                lock_range(a, F_OFD_SETLKW, F_RDLCK, 0, 4) == 0 &&
                                lock_range(b, F_OFD_SETLKW, F_RDLCK, 0, 4) == 0);
  check("a writer waits for both readers", lock_start(&thread, &w, c, F_OFD_SETLKW, F_WRLCK, 0, 4) &&
                                               !lock_returned(&w));
  check("one reader leaving is not enough", lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 4) == 0 &&
                                                !lock_wait_return(&w, 300));
  check("the last reader's unlock lets it in", lock_range(b, F_OFD_SETLK, F_UNLCK, 0, 4) == 0 &&
                                                   lock_wait_return(&w, 3000) && w.result == 0);
  pthread_join(thread, NULL);
  lock_range(c, F_OFD_SETLK, F_UNLCK, 0, 0);

  // Closing the last descriptor of a description releases its OFD locks; a
  // dup keeps the description, and its locks, alive.
  int d = dup(a);
  check("a dup of the holder", d >= 0 && lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10) == 0);
  check("a waiter on the dup's range", lock_start(&thread, &w, b, F_OFD_SETLKW, F_WRLCK, 0, 10));
  close(a);
  check("closing one descriptor keeps the OFD lock (the dup holds it)", !lock_wait_return(&w, 300));
  close(d);
  check("closing the last one releases it and wakes the waiter", lock_wait_return(&w, 3000) && w.result == 0);
  pthread_join(thread, NULL);
  lock_range(b, F_OFD_SETLK, F_UNLCK, 0, 0);

  // A process lock is released by closing any descriptor of the file.
  int p = open(path, O_RDWR), q = open(path, O_RDWR);
  check("a process (classic) write lock", p >= 0 && q >= 0 && lock_range(p, F_SETLKW, F_WRLCK, 0, 10) == 0);
  check("the process lock blocks an OFD waiter", lock_start(&thread, &w, b, F_OFD_SETLKW, F_WRLCK, 0, 10));
  check("the process's own F_SETLKW through another descriptor does not wait",
        lock_range(q, F_SETLKW, F_WRLCK, 0, 10) == 0);
  close(q);
  check("closing any descriptor of the file releases the process lock",
        lock_wait_return(&w, 3000) && w.result == 0);
  pthread_join(thread, NULL);
  errno = 0;
  check("F_SETLKW write lock on a read-only descriptor is EBADF",
        lock_range(ro, F_SETLKW, F_WRLCK, 0, 1) == -1 && errno == EBADF);
  errno = 0;
  check("F_OFD_SETLKW on a closed descriptor is EBADF",
        lock_range(1000, F_OFD_SETLKW, F_WRLCK, 0, 1) == -1 && errno == EBADF);
  errno = 0;
  check("F_OFD_SETLKW with a nonzero l_pid is EINVAL", ({
          struct flock bad;
          memset(&bad, 0, sizeof(bad));
          bad.l_type = F_WRLCK;
          bad.l_pid = 1;
          fcntl(b, F_OFD_SETLKW, &bad) == -1 && errno == EINVAL;
        }));
  close(p);
  close(b);
  close(c);
  close(ro);
  unlink(path);
}

static void lock_order(void) {
  char path[64];
  int a = lock_open_fixture(path, sizeof(path));
  int b = open(path, O_RDWR), c = open(path, O_RDWR);
  check("order: three descriptions", a >= 0 && b >= 0 && c >= 0);
  pthread_t first_thread, second_thread;
  struct lock_waiter first, second;
  check("order: held", lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10) == 0);
  check("order: a first waiter", lock_start(&first_thread, &first, b, F_OFD_SETLKW, F_WRLCK, 0, 10));
  check("order: a second waiter", lock_start(&second_thread, &second, c, F_OFD_SETLKW, F_WRLCK, 0, 10));
  lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 10);
  lock_sleep_ms(500);
  const int one = lock_returned(&first), two = lock_returned(&second);
  check("exactly one waiter gets the lock", one + two == 1);
#ifdef RECORD_LOCK_FIFO
  check("the earlier waiter first (Gesher serves waiters in arrival order)", one == 1);
#endif
  struct lock_waiter* winner = one ? &first : &second;
  struct lock_waiter* other = one ? &second : &first;
  check("the winner holds it", winner->result == 0);
  check("the other gets it once the winner unlocks",
        lock_range(winner->fd, F_OFD_SETLK, F_UNLCK, 0, 10) == 0 && lock_wait_return(other, 3000) &&
            other->result == 0);
  pthread_join(first_thread, NULL);
  pthread_join(second_thread, NULL);
  close(a);
  close(b);
  close(c);
  unlink(path);
}

static volatile sig_atomic_t lock_handled;
static void lock_on_signal(int sig) {
  (void)sig;
  lock_handled = 1;
}

static void lock_interrupt(void) {
  char path[64];
  int a = lock_open_fixture(path, sizeof(path));
  int b = open(path, O_RDWR);
  check("EINTR: two descriptions", a >= 0 && b >= 0 && lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10) == 0);
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = lock_on_signal;
  sigemptyset(&action.sa_mask);
  check("a SIGUSR1 handler without SA_RESTART", sigaction(SIGUSR1, &action, NULL) == 0);
  pthread_t thread;
  struct lock_waiter w;
  lock_handled = 0;
  check("a waiter blocks", lock_start(&thread, &w, b, F_OFD_SETLKW, F_WRLCK, 0, 10));
  check("a signal directed at it", pthread_kill(thread, SIGUSR1) == 0);
  check("runs the handler and fails the wait with EINTR",
        lock_wait_return(&w, 3000) && w.result == -1 && w.error == EINTR && lock_handled);
  pthread_join(thread, NULL);
  check("an interrupted wait published no lock", lock_query(a, F_OFD_GETLK, F_WRLCK, 0, 10, NULL) == F_UNLCK);

  action.sa_flags = SA_RESTART;
  check("with SA_RESTART", sigaction(SIGUSR1, &action, NULL) == 0);
  lock_handled = 0;
  check("a waiter blocks again", lock_start(&thread, &w, b, F_OFD_SETLKW, F_WRLCK, 0, 10));
  check("a signal directed at it", pthread_kill(thread, SIGUSR1) == 0);
  lock_sleep_ms(300);
  check("runs the handler and the wait goes on", lock_handled && !lock_returned(&w));
  check("until the lock is released", lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 10) == 0 &&
                                          lock_wait_return(&w, 3000) && w.result == 0);
  pthread_join(thread, NULL);
  signal(SIGUSR1, SIG_DFL);
  close(a);
  close(b);
  unlink(path);
}

// --- cross-process roles -----------------------------------------------------
// holder: takes a process write lock on bytes 0..9 of <dir>/file, publishes
//   <dir>/holding, waits for <dir>/waiting, then exits without unlocking.
// waiter: waits for <dir>/holding, publishes <dir>/waiting, F_SETLKW on the
//   same bytes: it must block until the holder's exit releases them.
// cycle-a: locks byte 0, publishes <dir>/a-locked, waits for <dir>/b-locked,
//   publishes <dir>/a-waiting and F_SETLKW on byte 1 (held by cycle-b).
// cycle-b: locks byte 1, publishes <dir>/b-locked, waits for <dir>/a-waiting,
//   then F_SETLKW on byte 0 would close the cycle: EDEADLK. It then unlocks
//   byte 1, so cycle-a's wait succeeds.

static void lock_mark(const char* dir, const char* name) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
  if (fd >= 0) close(fd);
}

static int lock_await(const char* dir, const char* name, int ms) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  for (int i = 0; i < ms / 5; ++i) {
    if (access(path, F_OK) == 0) return 1;
    lock_sleep_ms(5);
  }
  return 0;
}

static int lock_open_shared(const char* dir) {
  char path[512];
  snprintf(path, sizeof(path), "%s/file", dir);
  return open(path, O_CREAT | O_RDWR, 0600);
}

static int record_lock_role(const char* role, const char* dir) {
  int fd = lock_open_shared(dir);
  check("role: the shared file opens", fd >= 0);
  if (strcmp(role, "holder") == 0) {
    check("holder: takes the process lock", lock_range(fd, F_SETLKW, F_WRLCK, 0, 10) == 0);
    lock_mark(dir, "holding");
    check("holder: the waiter has started", lock_await(dir, "waiting", 20000));
    lock_sleep_ms(500);  // the waiter is blocked by now
    check("holder: exits holding the lock", 1);
  } else if (strcmp(role, "waiter") == 0) {
    check("waiter: the holder holds the lock", lock_await(dir, "holding", 20000));
    pid_t owner = 0;
    check("waiter: F_GETLK sees the other process's lock",
          lock_query(fd, F_GETLK, F_WRLCK, 0, 10, &owner) == F_WRLCK && owner != getpid());
    lock_mark(dir, "waiting");
    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    check("waiter: F_SETLKW returns once the holder exits", lock_range(fd, F_SETLKW, F_WRLCK, 0, 10) == 0);
    clock_gettime(CLOCK_MONOTONIC, &after);
    const long waited = (after.tv_sec - before.tv_sec) * 1000 + (after.tv_nsec - before.tv_nsec) / 1000000;
    check("waiter: it waited for the holder's exit", waited >= 300);
  } else if (strcmp(role, "cycle-a") == 0) {
    check("cycle-a: locks byte 0", lock_range(fd, F_SETLK, F_WRLCK, 0, 1) == 0);
    lock_mark(dir, "a-locked");
    check("cycle-a: cycle-b holds byte 1", lock_await(dir, "b-locked", 20000));
    lock_mark(dir, "a-waiting");
    check("cycle-a: its wait for byte 1 succeeds once cycle-b unlocks it",
          lock_range(fd, F_SETLKW, F_WRLCK, 1, 1) == 0);
  } else if (strcmp(role, "cycle-b") == 0) {
    check("cycle-b: cycle-a holds byte 0", lock_await(dir, "a-locked", 20000));
    check("cycle-b: locks byte 1", lock_range(fd, F_SETLK, F_WRLCK, 1, 1) == 0);
    lock_mark(dir, "b-locked");
    check("cycle-b: cycle-a is about to wait", lock_await(dir, "a-waiting", 20000));
    lock_sleep_ms(500);  // cycle-a is blocked in F_SETLKW by now
    errno = 0;
    check("cycle-b: a wait that closes the cycle is EDEADLK",
          lock_range(fd, F_SETLKW, F_WRLCK, 0, 1) == -1 && errno == EDEADLK);
    check("cycle-b: unlocks byte 1", lock_range(fd, F_SETLK, F_UNLCK, 1, 1) == 0);
    lock_sleep_ms(300);
  } else {
    check("role: known", 0);
  }
  if (fd >= 0) close(fd);
  return 0;
}

static void record_lock_contract(void) {
  lock_ofd_wakeups();
  lock_order();
  lock_interrupt();
}
