// A library whose constructor forks (arm64_fork_adversarial.c, mode ctor): the
// fork runs under the ELF loader's lock, held by the forking thread itself.
// With ARM64_FORK_CTOR_THREAD (mode ctorthread) the constructor starts a
// thread that forks and waits for it, as packers' loaders do (#683): the
// loader's lock is then held by the waiting thread, not the forking one.
// Meanwhile the constructor re-enters the loader (dlopen, dlsym) over and
// over, so forks land both inside and outside those re-entries.
// Only when one of them is set: mode cbfork loads it as a plain library.
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
int g_ctor_pid = -1;
int g_ctor_forks = 0;       // ctorthread: children that used the loader and exited 0
int g_ctor_reentries = 0;   // ctorthread: the constructor's loader re-entries meanwhile
enum { kThreadForks = 5 };
static atomic_int g_done;
static void* fork_thread(void* arg) {
  (void)arg;
  for (int i = 0; i < kThreadForks; ++i) {
    int pid = fork();
    if (pid == 0) {
      // The child: its only thread is this one; the loader is usable here
      // although the parent's constructor still holds the loader's lock.
      void* m = dlopen("libm.so", RTLD_NOW);
      _exit(m != NULL && dlsym(m, "cos") != NULL ? 0 : 5);
    }
    if (pid < 0) break;
    g_ctor_pid = pid;
    int status = 0;
    if (waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
      ++g_ctor_forks;
    }
  }
  atomic_store(&g_done, 1);
  return NULL;
}
__attribute__((constructor)) static void init(void) {
  if (getenv("ARM64_FORK_CTOR") != NULL) g_ctor_pid = fork();
  if (getenv("ARM64_FORK_CTOR_THREAD") != NULL) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, fork_thread, NULL) != 0) return;
    while (!atomic_load(&g_done)) {
      void* m = dlopen("libm.so", RTLD_NOW);
      if (m != NULL && dlsym(m, "sin") != NULL) ++g_ctor_reentries;
    }
    pthread_join(thread, NULL);
  }
}
