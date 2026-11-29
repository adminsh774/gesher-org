// A library whose constructor forks (arm64_fork_adversarial.c, mode ctor): the
// fork runs under the ELF loader's lock, held by the forking thread itself.
// With ARM64_FORK_CTOR_THREAD (mode ctorthread) the constructor starts a
// thread that forks and waits for it, as packers' loaders do: the loader's
// lock is then held by the waiting thread, not the forking one.
// Only when one of them is set: mode cbfork loads it as a plain library.
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
int g_ctor_pid = -1;
static void* fork_thread(void* arg) {
  (void)arg;
  int pid = fork();
  if (pid == 0) {
    // The child: its only thread is this one; the loader is usable here
    // although the parent's constructor still holds the loader's lock.
    void* m = dlopen("libm.so", RTLD_NOW);
    _exit(m != NULL ? 0 : 5);
  }
  g_ctor_pid = pid;
  return NULL;
}
__attribute__((constructor)) static void init(void) {
  if (getenv("ARM64_FORK_CTOR") != NULL) g_ctor_pid = fork();
  if (getenv("ARM64_FORK_CTOR_THREAD") != NULL) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, fork_thread, NULL) == 0) pthread_join(thread, NULL);
  }
}
