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
#include <setjmp.h>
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

static long lock_elapsed_ms(const struct timespec* since) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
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

struct lock_late_signal {
  int fd, other;
  volatile int spinning;
  int first, first_error, second, second_error;
};
static void* lock_late_signal_main(void* raw) {
  struct lock_late_signal* s = (struct lock_late_signal*)raw;
  __atomic_store_n(&s->spinning, 1, __ATOMIC_SEQ_CST);
  while (__atomic_load_n(&s->spinning, __ATOMIC_SEQ_CST) == 1) {
  }
  s->first = lock_range(s->fd, F_SETLKW, F_WRLCK, 0, 1);
  s->first_error = errno;
  s->second = lock_range(s->other, F_OFD_SETLKW, F_WRLCK, 2, 1);
  s->second_error = errno;
  return NULL;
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

  // A restarted wait keeps its place: the first waiter, interrupted and
  // restarted, still comes before a later one.
  int c = open(path, O_RDWR);
  pthread_t second_thread;
  struct lock_waiter second;
  // The previous case's waiter (over b) still holds the range: release it.
  check("restart order: held again", c >= 0 && lock_range(b, F_OFD_SETLK, F_UNLCK, 0, 10) == 0 &&
                                         lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10) == 0);
  check("restart order: a first waiter", lock_start(&thread, &w, b, F_OFD_SETLKW, F_WRLCK, 0, 10));
  check("restart order: a second waiter", lock_start(&second_thread, &second, c, F_OFD_SETLKW, F_WRLCK, 0, 10));
  lock_handled = 0;
  check("restart order: the first is interrupted and restarts", pthread_kill(thread, SIGUSR1) == 0);
  lock_sleep_ms(200);
  check("restart order: both still wait", lock_handled && !lock_returned(&w) && !lock_returned(&second));
  lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 10);
  lock_sleep_ms(500);
  check("restart order: exactly one gets the lock", lock_returned(&w) + lock_returned(&second) == 1);
#ifdef RECORD_LOCK_FIFO
  check("restart order: the restarted first waiter keeps its place (Gesher)", lock_returned(&w));
#endif
  struct lock_waiter* winner = lock_returned(&w) ? &w : &second;
  struct lock_waiter* other = winner == &w ? &second : &w;
  check("restart order: the other follows", lock_range(winner->fd, F_OFD_SETLK, F_UNLCK, 0, 10) == 0 &&
                                                lock_wait_return(other, 3000) && other->result == 0);
  pthread_join(thread, NULL);
  pthread_join(second_thread, NULL);
  signal(SIGUSR1, SIG_DFL);
  close(a);
  close(b);
  if (c >= 0) close(c);
  unlink(path);

  // A signal directed at a thread just before its F_SETLKW (on Gesher this
  // leaves the thread's interrupt request set) does not fail a request that
  // is free now; the handler runs, and a later wait is not failed by it.
  int d = lock_open_fixture(path, sizeof(path));
  int e = open(path, O_RDWR);
  action.sa_flags = 0;
  sigaction(SIGUSR1, &action, NULL);
  lock_handled = 0;
  struct lock_late_signal late = {d, e, 0, -2, 0, -2, 0};
  check("late signal: two descriptions", d >= 0 && e >= 0);
  check("late signal: a thread about to lock", pthread_create(&thread, NULL, lock_late_signal_main, &late) == 0);
  while (!__atomic_load_n(&late.spinning, __ATOMIC_SEQ_CST)) lock_sleep_ms(1);
  check("late signal: a signal directed at it first", pthread_kill(thread, SIGUSR1) == 0);
  lock_sleep_ms(100);
  __atomic_store_n(&late.spinning, 2, __ATOMIC_SEQ_CST);
  pthread_join(thread, NULL);
  check("late signal: its F_SETLKW on a free range still succeeds", late.first == 0);
  check("late signal: the handler ran", lock_handled);
  check("late signal: a later free F_OFD_SETLKW is not failed by the old signal", late.second == 0);
  signal(SIGUSR1, SIG_DFL);
  if (d >= 0) close(d);
  if (e >= 0) close(e);
  unlink(path);
}

// Steady lock traffic elsewhere (other files' commits wake every waiter on
// Gesher) must not keep a directed signal from interrupting a wait.
struct lock_traffic {
  int fd;
  volatile int running;
  long commits;
  struct timespec start, end;
};
static void* lock_traffic_main(void* raw) {
  struct lock_traffic* t = (struct lock_traffic*)raw;
  clock_gettime(CLOCK_MONOTONIC, &t->start);
  while (__atomic_load_n(&t->running, __ATOMIC_SEQ_CST)) {
    lock_range(t->fd, F_OFD_SETLK, F_WRLCK, 0, 1);
    lock_range(t->fd, F_OFD_SETLK, F_UNLCK, 0, 1);
    t->commits += 2;
    // About 1 ms between pairs, far more often than a waiter's 10 ms signal
    // check. Spun on the clock, holding no lock: a sleep can take a whole
    // 15.6 ms timer tick on Windows, and without any pause this thread
    // would hold Gesher's process-wide descriptor lock almost always (that
    // lock does not queue the other threads that wait for it fairly).
    struct timespec paused;
    clock_gettime(CLOCK_MONOTONIC, &paused);
    while (lock_elapsed_ms(&paused) < 1) {
    }
  }
  clock_gettime(CLOCK_MONOTONIC, &t->end);
  return NULL;
}

static sigjmp_buf lock_jump;
static volatile sig_atomic_t lock_jumped;
static void lock_jump_out(int sig) {
  (void)sig;
  lock_jumped = 1;
  siglongjmp(lock_jump, 1);
}
struct lock_jumper {
  int fd;
  volatile int state;  // 1 waiting, 2 came back by siglongjmp, 3 returned
  int result;
  volatile int release;
};
static void* lock_jumper_main(void* raw) {
  struct lock_jumper* j = (struct lock_jumper*)raw;
  if (sigsetjmp(lock_jump, 1) != 0) {
    __atomic_store_n(&j->state, 2, __ATOMIC_SEQ_CST);
    // Stay alive: a request left queued by a live thread is never pruned as
    // a dead owner's, so a stale one would hold back the later waiter.
    while (!__atomic_load_n(&j->release, __ATOMIC_SEQ_CST)) lock_sleep_ms(1);
    return NULL;
  }
  __atomic_store_n(&j->state, 1, __ATOMIC_SEQ_CST);
  j->result = lock_range(j->fd, F_OFD_SETLKW, F_WRLCK, 0, 10);
  __atomic_store_n(&j->state, 3, __ATOMIC_SEQ_CST);
  return NULL;
}

static void lock_signal_regressions(void) {
  char path[64], other_path[64];
  int a = lock_open_fixture(path, sizeof(path));
  int b = open(path, O_RDWR), c = open(path, O_RDWR);
  int traffic_fd = lock_open_fixture(other_path, sizeof(other_path));
  check("signal regressions: descriptions of two files", a >= 0 && b >= 0 && c >= 0 && traffic_fd >= 0);
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = lock_on_signal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGUSR1, &action, NULL);

  // B1: a signal during steady commit traffic.
  check("traffic: held", lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10) == 0);
  struct lock_traffic traffic;
  memset(&traffic, 0, sizeof(traffic));
  traffic.fd = traffic_fd;
  traffic.running = 1;
  pthread_t traffic_thread, thread;
  check("traffic: another file's locks commit continuously",
        pthread_create(&traffic_thread, NULL, lock_traffic_main, &traffic) == 0);
  struct lock_waiter w;
  lock_handled = 0;
  check("traffic: a waiter blocks", lock_start(&thread, &w, b, F_OFD_SETLKW, F_WRLCK, 0, 10));
  check("traffic: a signal directed at it", pthread_kill(thread, SIGUSR1) == 0);
  check("traffic: still ends the wait with EINTR",
        lock_wait_return(&w, 2000) && w.result == -1 && w.error == EINTR && lock_handled);
  if (!lock_returned(&w)) lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 10);
  pthread_join(thread, NULL);
  // Whatever the outcome, the next case starts with the range held over a.
  lock_range(b, F_OFD_SETLK, F_UNLCK, 0, 10);
  lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10);
  __atomic_store_n(&traffic.running, 0, __ATOMIC_SEQ_CST);
  pthread_join(traffic_thread, NULL);
  const double traffic_ms = (traffic.end.tv_sec - traffic.start.tv_sec) * 1000.0 +
                            (traffic.end.tv_nsec - traffic.start.tv_nsec) / 1e6;
  printf("  traffic: %ld commits in %.0f ms, one every %.2f ms\n", traffic.commits, traffic_ms,
         traffic.commits ? traffic_ms / traffic.commits : 0.0);

  // B2: a handler that leaves the wait with siglongjmp leaves no stale
  // waiter behind: a later waiter gets the range as soon as it is free.
  action.sa_handler = lock_jump_out;
  sigaction(SIGUSR1, &action, NULL);
  struct lock_jumper j = {b, 0, -2, 0};
  pthread_t jumper;
  lock_jumped = 0;
  check("siglongjmp: a waiter blocks", pthread_create(&jumper, NULL, lock_jumper_main, &j) == 0);
  while (__atomic_load_n(&j.state, __ATOMIC_SEQ_CST) == 0) lock_sleep_ms(1);
  lock_sleep_ms(200);
  check("siglongjmp: its handler jumps out of the wait", pthread_kill(jumper, SIGUSR1) == 0);
  for (int i = 0; i < 3000 && __atomic_load_n(&j.state, __ATOMIC_SEQ_CST) != 2; ++i) lock_sleep_ms(1);
  check("siglongjmp: the thread came back through siglongjmp and stays alive",
        lock_jumped && __atomic_load_n(&j.state, __ATOMIC_SEQ_CST) == 2);
  struct lock_waiter later;
  check("siglongjmp: a later waiter", lock_start(&thread, &later, c, F_OFD_SETLKW, F_WRLCK, 0, 10));
  struct timespec released;
  clock_gettime(CLOCK_MONOTONIC, &released);
  check("siglongjmp: the holder releases", lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 10) == 0);
  // A stale earlier request would hold the free range back for the whole
  // 250 ms arrival grace (measured from the release, so never less); a commit
  // wakes the later waiter at once.
  const int later_returned = lock_wait_return(&later, 2000);
  const long waited = later_returned ? (later.returned.tv_sec - released.tv_sec) * 1000 +
                                           (later.returned.tv_nsec - released.tv_nsec) / 1000000
                                     : -1;
  printf("  siglongjmp: the later waiter returned %ld ms after the release\n", waited);
  check("siglongjmp: the later waiter takes it at once (no stale earlier waiter)",
        later_returned && later.result == 0 && waited >= 0 && waited < 200);
  pthread_join(thread, NULL);
  __atomic_store_n(&j.release, 1, __ATOMIC_SEQ_CST);
  pthread_join(jumper, NULL);
  check("siglongjmp: the jumped description can lock again",
        lock_range(c, F_OFD_SETLK, F_UNLCK, 0, 10) == 0 && lock_range(b, F_OFD_SETLKW, F_WRLCK, 0, 10) == 0);
  signal(SIGUSR1, SIG_DFL);
  close(a);
  close(b);
  close(c);
  close(traffic_fd);
  unlink(path);
  unlink(other_path);
}

// Re-entry after an SA_RESTART handler when waiters around the restarted one
// left while its handler ran. Queue x, p, w, s, q; w's handler parks.
// predecessor: x and s leave; w re-enters after p, its predecessor (its old
// index 2 would put it after q). old index: p and s leave and r arrives; w
// re-enters at index 2, before r (not at the end).
static volatile int lock_parked, lock_unpark;
static void lock_park(int sig) {
  (void)sig;
  __atomic_store_n(&lock_parked, 1, __ATOMIC_SEQ_CST);
  while (!__atomic_load_n(&lock_unpark, __ATOMIC_SEQ_CST)) lock_sleep_ms(1);
}

// Releases the holder; each waiter, once it has the range, unlocks it.
static void lock_serve(const char* name, int holder, struct lock_waiter** order, int n) {
  int served[8] = {0}, all = 1, in_order = 1;
  lock_range(holder, F_OFD_SETLK, F_UNLCK, 0, 10);
  for (int step = 0; step < n && all; ++step) {
    int winner = -1;
    for (int ms = 0; ms < 3000 && winner < 0; ++ms) {
      for (int i = 0; i < n && winner < 0; ++i)
        if (!served[i] && lock_returned(order[i])) winner = i;
      if (winner < 0) lock_sleep_ms(1);
    }
    if (winner < 0 || order[winner]->result != 0) {
      all = 0;
      break;
    }
    if (winner != step) in_order = 0;
    served[winner] = 1;
    lock_range(order[winner]->fd, F_OFD_SETLK, F_UNLCK, 0, 10);
  }
  char label[128];
  snprintf(label, sizeof(label), "re-entry (%s): every waiter gets the range in turn", name);
  check(label, all);
#ifdef RECORD_LOCK_FIFO
  snprintf(label, sizeof(label), "re-entry (%s): queue order, the restarted waiter at its re-entry place (Gesher)", name);
  check(label, in_order);
#else
  (void)in_order;
#endif
}

static void lock_reentry_case(int old_index) {
  const char* name = old_index ? "old index" : "predecessor";
  char path[64];
  int a = lock_open_fixture(path, sizeof(path));
  int fd[6];
  int opened = a >= 0;
  for (int i = 0; i < 6; ++i) {
    fd[i] = open(path, O_RDWR);
    opened &= fd[i] >= 0;
  }
  check("re-entry: descriptions", opened && lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10) == 0);
  enum { X, P, W, S, Q, R };
  pthread_t thread[6];
  struct lock_waiter waiter[6];
  int started = 1;
  for (int i = X; i <= Q; ++i)
    started &= lock_start(&thread[i], &waiter[i], fd[i], F_OFD_SETLKW, F_WRLCK, 0, 10);
  check("re-entry: five waiters queue in order", started);
  lock_parked = 0;
  lock_unpark = 0;
  check("re-entry: the middle waiter's SA_RESTART handler runs", pthread_kill(thread[W], SIGUSR1) == 0);
  for (int i = 0; i < 3000 && !__atomic_load_n(&lock_parked, __ATOMIC_SEQ_CST); ++i) lock_sleep_ms(1);
  check("re-entry: the handler is running", __atomic_load_n(&lock_parked, __ATOMIC_SEQ_CST));
  const int first = old_index ? P : X;
  pthread_kill(thread[first], SIGUSR2);
  pthread_kill(thread[S], SIGUSR2);
  check("re-entry: two other waiters leave with EINTR meanwhile",
        lock_wait_return(&waiter[first], 3000) && waiter[first].result == -1 && waiter[first].error == EINTR &&
            lock_wait_return(&waiter[S], 3000) && waiter[S].result == -1 && waiter[S].error == EINTR);
  pthread_join(thread[first], NULL);
  pthread_join(thread[S], NULL);
  if (old_index)
    check("re-entry: a new waiter arrives meanwhile",
          lock_start(&thread[R], &waiter[R], fd[R], F_OFD_SETLKW, F_WRLCK, 0, 10));
  __atomic_store_n(&lock_unpark, 1, __ATOMIC_SEQ_CST);
  lock_sleep_ms(200);
  check("re-entry: the restarted waiter waits again", !lock_returned(&waiter[W]));
  if (old_index) {
    struct lock_waiter* order[] = {&waiter[X], &waiter[Q], &waiter[W], &waiter[R]};
    lock_serve(name, a, order, 4);
    pthread_join(thread[R], NULL);
  } else {
    struct lock_waiter* order[] = {&waiter[P], &waiter[W], &waiter[Q]};
    lock_serve(name, a, order, 3);
  }
  for (int i = X; i <= Q; ++i)
    if (i != first && i != S) pthread_join(thread[i], NULL);
  close(a);
  for (int i = 0; i < 6; ++i)
    if (fd[i] >= 0) close(fd[i]);
  unlink(path);
}

static void lock_reentry(void) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = lock_park;
  action.sa_flags = SA_RESTART;
  sigemptyset(&action.sa_mask);
  check("re-entry: a parking SA_RESTART SIGUSR1 handler", sigaction(SIGUSR1, &action, NULL) == 0);
  action.sa_handler = lock_on_signal;
  action.sa_flags = 0;
  check("re-entry: a SIGUSR2 handler without SA_RESTART", sigaction(SIGUSR2, &action, NULL) == 0);
  lock_reentry_case(0);
  lock_reentry_case(1);
  signal(SIGUSR1, SIG_DFL);
  signal(SIGUSR2, SIG_DFL);
}

// Many waiters: the wait costs little CPU (a measurement, printed; the bound
// is generous). Linux's waiters sleep in the kernel.
static void lock_many_waiters(void) {
  char path[64];
  int a = lock_open_fixture(path, sizeof(path));
  check("many waiters: holder", a >= 0 && lock_range(a, F_OFD_SETLK, F_WRLCK, 0, 10) == 0);
  enum { kWaiters = 24 };
  pthread_t threads[kWaiters];
  struct lock_waiter waiters[kWaiters];
  int fds[kWaiters];
  int started = 1;
  for (int i = 0; i < kWaiters; ++i) {
    fds[i] = open(path, O_RDWR);
    memset(&waiters[i], 0, sizeof(waiters[i]));
    waiters[i].fd = fds[i];
    waiters[i].command = F_OFD_SETLKW;
    waiters[i].type = F_RDLCK;
    waiters[i].start = 0;
    waiters[i].length = 10;
    if (fds[i] < 0 || pthread_create(&threads[i], NULL, lock_waiter_main, &waiters[i]) != 0) started = 0;
  }
  check("many waiters: 24 readers wait", started);
  lock_sleep_ms(300);
  struct timespec cpu_before, cpu_after, wall;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_before);
  clock_gettime(CLOCK_MONOTONIC, &wall);
  lock_sleep_ms(1000);
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_after);
  const long cpu_ms = (cpu_after.tv_sec - cpu_before.tv_sec) * 1000 +
                      (cpu_after.tv_nsec - cpu_before.tv_nsec) / 1000000;
  printf("  many waiters: %ld ms CPU in %ld ms waiting (24 waiters)\n", cpu_ms, lock_elapsed_ms(&wall));
  check("many waiters: they cost under 300 ms CPU per second", cpu_ms < 300);
  check("many waiters: one unlock lets every reader in", lock_range(a, F_OFD_SETLK, F_UNLCK, 0, 10) == 0);
  int all = 1;
  for (int i = 0; i < kWaiters; ++i) {
    if (!lock_wait_return(&waiters[i], 5000) || waiters[i].result != 0) all = 0;
  }
  check("many waiters: all acquired their shared lock", all);
  for (int i = 0; i < kWaiters; ++i) {
    pthread_join(threads[i], NULL);
    if (fds[i] >= 0) close(fds[i]);
  }
  close(a);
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
  char path[1100];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
  if (fd >= 0) close(fd);
}

static int lock_await(const char* dir, const char* name, int ms) {
  char path[1100];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  for (int i = 0; i < ms / 5; ++i) {
    if (access(path, F_OK) == 0) return 1;
    lock_sleep_ms(5);
  }
  return 0;
}

static int lock_open_shared(const char* dir) {
  char path[1100];
  snprintf(path, sizeof(path), "%s/file", dir);
  return open(path, O_CREAT | O_RDWR, 0600);
}

static void lock_mark_pid(const char* dir, const char* name) {
  char path[1100], text[32];
  snprintf(path, sizeof(path), "%s/%s.tmp", dir, name);
  int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
  if (fd < 0) return;
  const int n = snprintf(text, sizeof(text), "%d\n", (int)getpid());
  if (write(fd, text, (size_t)n) != n) { close(fd); return; }
  close(fd);
  char final_path[1100];
  snprintf(final_path, sizeof(final_path), "%s/%s", dir, name);
  rename(path, final_path);
}

static pid_t lock_read_pid(const char* dir, const char* name) {
  char path[1100], text[32] = {0};
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  int fd = open(path, O_RDONLY);
  if (fd < 0) return 0;
  const ssize_t n = read(fd, text, sizeof(text) - 1);
  close(fd);
  return n > 0 ? (pid_t)atoi(text) : 0;
}

// A holder that releases its process lock while staying alive: by unlocking
// (unlock-holder) or by closing its descriptor (close-holder); the other
// process waits with F_SETLKW (release-waiter) or lockf(F_LOCK) (lockf-waiter).
static void lock_release_holder(int fd, const char* dir, int by_close) {
  check("holder: takes the process lock", lock_range(fd, F_SETLKW, F_WRLCK, 0, 10) == 0);
  lock_mark(dir, "holding");
  check("holder: the waiter has started", lock_await(dir, "waiting", 20000));
  lock_sleep_ms(500);  // the waiter is blocked by now
  if (by_close) check("holder: closes its descriptor, still running", close(fd) == 0);
  else check("holder: unlocks, still running", lock_range(fd, F_SETLK, F_UNLCK, 0, 10) == 0);
  check("holder: the waiter took the lock", lock_await(dir, "acquired", 20000));
  int probe = lock_open_shared(dir);
  pid_t owner = 0;
  check("holder: F_GETLK now sees the waiter's lock",
        probe >= 0 && lock_query(probe, F_GETLK, F_WRLCK, 0, 10, &owner) == F_WRLCK && owner != getpid());
  if (probe >= 0) close(probe);
  lock_mark(dir, "checked");
}

static void lock_release_waiter(int fd, const char* dir, int use_lockf) {
  check("waiter: the holder holds the lock", lock_await(dir, "holding", 20000));
  lock_mark(dir, "waiting");
  struct timespec before;
  clock_gettime(CLOCK_MONOTONIC, &before);
  int result;
  if (use_lockf) result = lseek(fd, 0, SEEK_SET) == 0 ? lockf(fd, F_LOCK, 10) : -1;
  else result = lock_range(fd, F_SETLKW, F_WRLCK, 0, 10);
  check(use_lockf ? "waiter: a contended lockf(F_LOCK) returns once released"
                  : "waiter: F_SETLKW returns once the live holder releases", result == 0);
  check("waiter: it waited for the release", lock_elapsed_ms(&before) >= 300);
  lock_mark(dir, "acquired");
  check("waiter: the holder checked", lock_await(dir, "checked", 20000));
}

struct lock_classic_waiter {
  int fd, result, error;
};
static void* lock_classic_wait(void* raw) {
  struct lock_classic_waiter* w = (struct lock_classic_waiter*)raw;
  w->result = lock_range(w->fd, F_SETLKW, F_WRLCK, 0, 10);
  w->error = errno;
  return NULL;
}

static int record_lock_role(const char* role, const char* dir) {
  int fd = lock_open_shared(dir);
  check("role: the shared file opens", fd >= 0);
  if (strcmp(role, "unlock-holder") == 0 || strcmp(role, "close-holder") == 0 ||
      strcmp(role, "lockf-holder") == 0) {
    lock_release_holder(fd, dir, strcmp(role, "close-holder") == 0);
    if (strcmp(role, "close-holder") == 0) fd = -1;
  } else if (strcmp(role, "release-waiter") == 0 || strcmp(role, "close-waiter") == 0 ||
             strcmp(role, "lockf-waiter") == 0) {
    lock_release_waiter(fd, dir, strcmp(role, "lockf-waiter") == 0);
  } else if (strcmp(role, "intr-holder") == 0) {
    check("intr-holder: takes the process lock", lock_range(fd, F_SETLKW, F_WRLCK, 0, 10) == 0);
    lock_mark(dir, "holding");
    check("intr-holder: the waiter is done", lock_await(dir, "done", 20000));
  } else if (strcmp(role, "intr-waiter") == 0) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = lock_on_signal;
    sigemptyset(&action.sa_mask);
    check("intr-waiter: a SIGUSR1 handler without SA_RESTART", sigaction(SIGUSR1, &action, NULL) == 0);
    check("intr-waiter: the other process holds the lock", lock_await(dir, "holding", 20000));
    struct lock_classic_waiter w = {fd, -2, 0};
    pthread_t thread;
    lock_handled = 0;
    check("intr-waiter: a classic F_SETLKW blocks", pthread_create(&thread, NULL, lock_classic_wait, &w) == 0);
    lock_sleep_ms(400);
    check("intr-waiter: a signal directed at the waiting thread", pthread_kill(thread, SIGUSR1) == 0);
    pthread_join(thread, NULL);
    check("intr-waiter: the classic wait fails with EINTR after the handler",
          w.result == -1 && w.error == EINTR && lock_handled);
    signal(SIGUSR1, SIG_DFL);
    lock_mark(dir, "done");
  } else if (strcmp(role, "stop-holder") == 0) {
    // The other process is the earliest waiter, then stopped: a later waiter
    // (here a thread over another open file description) still gets the
    // free range, as on Linux, where the first waiter to run wins.
    int later = lock_open_shared(dir);
    check("stop-holder: an OFD lock", later >= 0 && lock_range(fd, F_OFD_SETLKW, F_WRLCK, 0, 10) == 0);
    lock_mark(dir, "holding");
    check("stop-holder: the early waiter is waiting", lock_await(dir, "waiting", 20000));
    lock_sleep_ms(500);
    const pid_t early = lock_read_pid(dir, "waiting");
    check("stop-holder: stops the early waiter", early > 0 && kill(early, SIGSTOP) == 0);
    pthread_t thread;
    struct lock_waiter w;
    check("stop-holder: a later waiter", lock_start(&thread, &w, later, F_OFD_SETLKW, F_WRLCK, 0, 10));
    check("stop-holder: releases", lock_range(fd, F_OFD_SETLK, F_UNLCK, 0, 10) == 0);
    check("stop-holder: the later waiter is not held back by the stopped one",
          lock_wait_return(&w, 3000) && w.result == 0);
    pthread_join(thread, NULL);
    check("stop-holder: the later waiter releases", lock_range(later, F_OFD_SETLK, F_UNLCK, 0, 10) == 0);
    check("stop-holder: continues the early waiter", early > 0 && kill(early, SIGCONT) == 0);
    check("stop-holder: which then gets the lock", lock_await(dir, "acquired", 20000));
    close(later);
  } else if (strcmp(role, "stop-waiter") == 0) {
    check("stop-waiter: the other process holds the lock", lock_await(dir, "holding", 20000));
    lock_mark_pid(dir, "waiting");
    check("stop-waiter: its wait succeeds after it is continued",
          lock_range(fd, F_OFD_SETLKW, F_WRLCK, 0, 10) == 0);
    lock_mark(dir, "acquired");
  } else if (strcmp(role, "holder") == 0) {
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
  lock_signal_regressions();
  lock_reentry();
  lock_many_waiters();
}
