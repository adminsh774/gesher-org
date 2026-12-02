// Unit test for the L9 TLS registration contract (F-L9-5b): the failure
// sentinel and the prepare/publish extent discipline, exercised through
// the real native wrapper (compat/arm64/arm64_runtime_native.cc) over the
// real TLS allocator (compat/elf/tls.cc). Host independent: the POSIX
// path of tls.cc plus the fork-set stub beside this file. Exit status
// 0 = every check passed.
#include <stdint.h>
#include <stdio.h>

#include <cstring>
#include <thread>

#include <gesher/arm64_runtime.h>

#include "tls.h"

// Defined by the ELF loader's native path in production; the wrapper
// only takes its address.
extern "C" uint64_t gesher_tlsdesc_static(const uint64_t* descriptor) {
  return descriptor[1];
}

#if defined(__linux__)
// tls.cc's POSIX path asks pthread_threadid_np for a stable per-thread
// identity (a Darwin/BSD API); the kernel tid is exactly that on Linux.
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
extern "C" int pthread_threadid_np(pthread_t, uint64_t* id) {
  *id = static_cast<uint64_t>(syscall(SYS_gettid));
  return 0;
}
#endif

namespace {
int g_failures = 0;
int g_checks = 0;
#define CHECK(cond)                                                      \
  do {                                                                   \
    ++g_checks;                                                          \
    if (!(cond)) {                                                       \
      ++g_failures;                                                      \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);            \
    }                                                                    \
  } while (0)

using gesher::arm64::kTlsRegisterFailed;

uint8_t ReadAt(int64_t offset) {
  const uintptr_t tp = gesher::elf::TlsCurrentThreadPointer();
  return *reinterpret_cast<const uint8_t*>(tp + static_cast<uintptr_t>(offset));
}

uint8_t ReadAtInFreshThread(int64_t offset) {
  uint8_t value = 0xEE;
  std::thread reader([&] {
    if (gesher::elf::TlsSetupThread()) value = ReadAt(offset);
  });
  reader.join();
  return value;
}

void TestSentinelAndExtents() {
  CHECK(kTlsRegisterFailed == INT64_MIN);
  CHECK(gesher::elf::TlsSetupThread());

  // A module that fits the static reserve registers below the thread
  // pointer (variant II), aligned, and never as the sentinel.
  const int64_t offset = gesher::arm64::TlsRegister(64, 16);
  CHECK(offset != kTlsRegisterFailed);
  CHECK(offset <= -64);
  CHECK(offset % 16 == 0);

  uint8_t image_a[64];
  uint8_t image_b[64];
  std::memset(image_a, 0xA5, sizeof(image_a));
  std::memset(image_b, 0x3C, sizeof(image_b));

  // Prepare with the registered extent: visible to this thread.
  CHECK(gesher::arm64::TlsPrepare(offset, image_a, sizeof(image_a), 64));
  CHECK(ReadAt(offset) == 0xA5);
  CHECK(ReadAt(offset + 63) == 0xA5);

  // Extent mismatches are refused and leave the module unmutated.
  CHECK(!gesher::arm64::TlsPrepare(offset, image_b, sizeof(image_b), 128));
  CHECK(!gesher::arm64::TlsPrepare(offset, image_b, 65, 64));
  CHECK(ReadAt(offset) == 0xA5);
  CHECK(!gesher::arm64::TlsPrepare(-4096, image_b, sizeof(image_b), 64));

  // A mismatched publish must not publish: a fresh thread still sees
  // zeroes, not image B.
  gesher::arm64::TlsPublish(offset, image_b, sizeof(image_b), 128);
  CHECK(ReadAtInFreshThread(offset) == 0);

  // The correct publish reaches threads set up afterwards.
  gesher::arm64::TlsPublish(offset, image_b, sizeof(image_b), 64);
  CHECK(ReadAtInFreshThread(offset) == 0x3C);

  // A module larger than the static reserve fails with the sentinel,
  // exactly, and the failure leaves no residue behind.
  const int64_t failed = gesher::arm64::TlsRegister((1 << 20) + 4096, 16);
  CHECK(failed == kTlsRegisterFailed);
  const int64_t second = gesher::arm64::TlsRegister(32, 8);
  CHECK(second != kTlsRegisterFailed);
  CHECK(second != offset);

  // Rollback removes the registration; a repeat and later prepares fail.
  CHECK(gesher::arm64::TlsRollback(second, 32));
  CHECK(!gesher::arm64::TlsRollback(second, 32));
  CHECK(!gesher::arm64::TlsPrepare(second, image_a, 32, 32));
}
}  // namespace

int main() {
  TestSentinelAndExtents();
  printf("tls_register_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
