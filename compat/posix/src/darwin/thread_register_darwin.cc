// gesher-base: the per-thread pointer behind ART's thread register, on
// Darwin. x18 and TPIDR_EL0 belong to the platform, so the pointer
// lives in a pthread key; gesher_thread_self_slot holds the key index
// for the runtime's assembly path (which on Darwin reads through
// gesher_get_thread_register instead of a fixed offset).
#include <pthread.h>
#include <stdint.h>

#include <atomic>

extern "C" uintptr_t gesher_thread_self_slot;


namespace {

pthread_key_t g_key;
std::atomic<bool> g_ready{false};

void EnsureKey() {
  bool expected = false;
  if (g_ready.compare_exchange_strong(expected, true)) {
    pthread_key_create(&g_key, nullptr);
    gesher_thread_self_slot = static_cast<uintptr_t>(g_key);
  }
}

}  // namespace

extern "C" {

uintptr_t gesher_thread_self_slot = 0;

void gesher_set_thread_register(void* value) {
  EnsureKey();
  pthread_setspecific(g_key, value);
}

void* gesher_get_thread_register_darwin(void) {
  EnsureKey();
  return pthread_getspecific(g_key);
}

int gesher_thread_register_is_fixed(void) {
  // No fixed hardware slot exists on Darwin; compiled code must go
  // through gesher_get_thread_register.
  return 0;
}

}  // extern "C"
