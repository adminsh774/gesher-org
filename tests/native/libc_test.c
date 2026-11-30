// An x86-64 Android shared object that uses bionic's libc, libm, libdl,
// liblog and pthread, for the bionic shim's check (compat/bionic). Built by
// the NDK in .github/workflows/native-libs.yml *with* libc (DT_NEEDED libc.so,
// libm.so, libdl.so, liblog.so) but with -fno-stack-protector and no
// thread_local, so it does not touch %fs (docs/decisions/0014).
//
// elf_load_test calls gesher_selftest(), which runs every check, prints each
// result with printf (itself a check of the shim's variadic bridge) and
// returns the number of failures.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <link.h>
#include <malloc.h>
#include <math.h>
#include <mntent.h>
#include <pthread.h>
#include <regex.h>
#include <search.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static int failures = 0;

static void check(const char* what, int ok) {
  printf("  %-48s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++failures;
}

static void check_str(const char* what, const char* got, const char* want) {
  int ok = strcmp(got, want) == 0;
  if (ok) {
    check(what, 1);
  } else {
    printf("  %-48s FAIL  got \"%s\", want \"%s\"\n", what, got, want);
    ++failures;
  }
}

#include "timerfd_syscall_test.inc"
#include "tgnet_event_loop_test.inc"
#include "epoll_nested_test.inc"
#include "event_loop_contract_test.inc"
#include "epoll_readiness_contract_test.inc"
#include "allocation_test.inc"
#include "memmem_test.inc"
#include "memrchr_contract.inc"
#include "system_contract_test.inc"
#include "socket_control_test.inc"
#include "socket_timeout_contract_test.inc"
#include "directory_contract_test.inc"
#include "scandir_sort_contract_test.inc"
#include "semaphore_contract_test.inc"
#include "file_allocation_contract_test.inc"
#include "positioned_io_contract_test.inc"
#include "memfd_contract_test.inc"
#include "utc_time_contract_test.inc"
#include "pthread_key_contract_test.inc"
#include "pthread_clock_contract_test.inc"
#include "poll_timeout_contract_test.inc"
#include "addrinfo_contract_test.inc"
#include "ordinary_os_contract_test.inc"
#include "sendfile_contract_test.inc"
#include "freopen_mode_contract_test.inc"
#include "file_description_contract_test.inc"
#include "stdio_ofd_contract.inc"
#define GESHER_STDIO_SCAN_NO_WIDE 1
#include "stdio_scan_contract.inc"
#include "statvfs_contract_test.inc"
#include "sleep_contract_test.inc"
#include "bionic_signal_range_contracts.h"
#include "bionic_tgkill_contracts.h"
#include "stream_device_contract_test.inc"
#include "regex_scaling_contract.inc"

// --- memory and strings -------------------------------------------------------

static void test_memory(void) {
  char* p = malloc(100);
  check("malloc", p != NULL && ((uintptr_t)p & 15) == 0);
  memset(p, 'x', 99);
  p[99] = 0;
  p = realloc(p, 1000);
  check("realloc keeps contents", p != NULL && strlen(p) == 99);
  free(p);
  int* z = calloc(256, sizeof(int));
  int all_zero = 1;
  for (int i = 0; i < 256; ++i) all_zero &= z[i] == 0;
  check("calloc zeroes", all_zero);
  free(z);
  void* a = NULL;
  check("posix_memalign(256)", posix_memalign(&a, 256, 1000) == 0 && ((uintptr_t)a & 255) == 0);
  memset(a, 1, 1000);
  a = realloc(a, 2000);
  check("realloc of aligned memory", a != NULL && ((unsigned char*)a)[999] == 1);
  free(a);
  // mallinfo: what the allocator has mapped and allocated; a live 4 MiB block
  // is counted, and the allocated bytes fit in the mapped ones. (The block
  // escapes through a volatile, so the compiler keeps the allocation.)
  static char* volatile live_block;
  struct mallinfo before = mallinfo();
  char* big = malloc(4 << 20);
  memset(big, 1, 4 << 20);
  live_block = big;
  struct mallinfo during = mallinfo();
  check("mallinfo counts allocated bytes",
        during.uordblks >= before.uordblks + (4u << 20) - (64u << 10) && during.uordblks > 0);
  check("mallinfo: allocated fit in mapped, the rest is free",
        during.hblkhd >= during.uordblks && during.fordblks == during.hblkhd - during.uordblks);
  free(big);
  // mallopt: purging unused memory succeeds (1); an option the heap does not
  // support, or one no allocator knows, fails (0), as malloc.h specifies.
  check("mallopt(M_PURGE) succeeds", mallopt(M_PURGE, 0) == 1);
  check("mallopt(M_PURGE_ALL) succeeds", mallopt(M_PURGE_ALL, 0) == 1);
  check("mallopt(unknown option) fails", mallopt(12345, 0) == 0);
  // No memory tags: the NONE level holds already; a tagging level fails.
  check("mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, NONE) succeeds",
        mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, M_HEAP_TAGGING_LEVEL_NONE) == 1);
  check("mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, TBI) fails",
        mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, M_HEAP_TAGGING_LEVEL_TBI) == 0);
}

static void test_strings(void) {
  char* d = strdup("gesher");
  check_str("strdup", d, "gesher");
  free(d);
  check("strlen", strlen("bionic") == 6);
  check("strcmp", strcmp("a", "b") < 0 && strcmp("b", "a") > 0);
  check("strchr", strchr("hello", 'l') != NULL && *strchr("hello", 'l') == 'l');
  // long is 64-bit under bionic LP64.
  long big = strtol("9000000000", NULL, 10);
  check("strtol returns a 64-bit long", big == 9000000000L);
  check("strtoul hex", strtoul("ffffffffff", NULL, 16) == 0xffffffffffUL);
  check("atoi", atoi("-42") == -42);
}

// fnmatch with bionic's flag values (FNM_NOESCAPE 0x01, FNM_PATHNAME 0x02),
// each flag on its own, so swapped values would fail (Opera's libopera.so).
// getrlimit answers EFAULT for a buffer it cannot write, as the kernel does:
// Chromium's ProtectedMemory checks a page is read-only exactly this way
// (getrlimit(RLIMIT_NPROC, page) must fail with EFAULT, or it traps).
static void test_getrlimit_fault(void) {
  long page = sysconf(_SC_PAGESIZE);
  char* p = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    check("getrlimit fault: mmap", 0);
    return;
  }
  check("getrlimit into a writable page succeeds", getrlimit(RLIMIT_NPROC, (struct rlimit*)p) == 0);
  check("mprotect PROT_READ", mprotect(p, (size_t)page, PROT_READ) == 0);
  errno = 0;
  check("getrlimit into a read-only page fails with EFAULT",
        getrlimit(RLIMIT_NPROC, (struct rlimit*)p) == -1 && errno == EFAULT);
  check("mprotect PROT_NONE", mprotect(p, (size_t)page, PROT_NONE) == 0);
  errno = 0;
  check("getrlimit into an inaccessible page fails with EFAULT",
        getrlimit(RLIMIT_NOFILE, (struct rlimit*)p) == -1 && errno == EFAULT);
  munmap(p, (size_t)page);
  struct rlimit on_stack;
  check("getrlimit into the stack succeeds",
        getrlimit(RLIMIT_NOFILE, &on_stack) == 0 && on_stack.rlim_cur > 0);
}

static void test_fnmatch(void) {
  check("fnmatch matches and reports FNM_NOMATCH",
        fnmatch("*.so", "libopera.so", 0) == 0 && fnmatch("*.so", "libopera.a", 0) == FNM_NOMATCH);
  check("fnmatch FNM_PATHNAME: '*' does not cross '/'",
        fnmatch("lib/*", "lib/x86_64/a.so", FNM_PATHNAME) == FNM_NOMATCH &&
        fnmatch("lib/*", "lib/x86_64/a.so", 0) == 0);
  check("fnmatch FNM_NOESCAPE: '\\' is an ordinary character",
        fnmatch("a\\*", "a\\x", FNM_NOESCAPE) == 0 && fnmatch("a\\*", "a*", FNM_NOESCAPE) == FNM_NOMATCH &&
        fnmatch("a\\*", "a*", 0) == 0);
  check("fnmatch FNM_PERIOD and FNM_CASEFOLD",
        fnmatch("*", ".hidden", FNM_PERIOD) == FNM_NOMATCH && fnmatch("*.SO", "a.so", FNM_CASEFOLD) == 0);
}

// bionic's ctype table, read directly by code built for an old API level
// (WhatsApp's libar-bundle3.so: `_ctype_[1 + c] & 7` is isalnum).
extern const char* _ctype_;

static void test_ctype_table(void) {
  int ok = _ctype_ != NULL && _ctype_[0] == 0;
  ok = ok && (_ctype_[1 + 'Q'] & 0x01) && (_ctype_[1 + 'q'] & 0x02) && (_ctype_[1 + '7'] & 0x04);
  ok = ok && (_ctype_[1 + 'f'] & 0x40) && !(_ctype_[1 + 'g'] & 0x40);
  ok = ok && (_ctype_[1 + ' '] & 0x08) && (_ctype_[1 + 9] & 0x20) && (_ctype_[1 + '_'] & 0x10);
  ok = ok && (_ctype_[1 + '_'] & 7) == 0 && _ctype_[1 + 200] == 0;
  check("_ctype_ classes ASCII as the C locale does", ok);
}

// /dev/urandom through stdio: mbedtls seeds its DRBG with fread from
// fopen("/dev/urandom"), and WhatsApp aborts when that yields nothing. The
// device is a NUL handle that read() fills; a FILE's own reads must use it too.
static void test_urandom_stdio(void) {
  unsigned char a[64], b[64];
  memset(a, 0, sizeof(a));
  memset(b, 0, sizeof(b));
  FILE* f = fopen("/dev/urandom", "rb");
  check("fopen(\"/dev/urandom\")", f != NULL);
  if (f == NULL) return;
  setbuf(f, NULL);  // as mbedtls does
  size_t n = fread(a, 1, sizeof(a), f);
  size_t m = fread(b, sizeof(b), 1, f);
  int c = fgetc(f);
  fclose(f);
  int nonzero = 0;
  for (size_t i = 0; i < sizeof(a); ++i) nonzero |= a[i];
  check("fread of /dev/urandom fills the buffer", n == sizeof(a) && m == 1 && nonzero);
  check("two reads of /dev/urandom differ", memcmp(a, b, sizeof(a)) != 0);
  check("fgetc of /dev/urandom gives a byte", c != EOF);
  FILE* z = fopen("/dev/zero", "rb");
  memset(a, 0xAA, sizeof(a));
  check("fread of /dev/zero gives zeros",
        z != NULL && fread(a, 1, sizeof(a), z) == sizeof(a) && a[0] == 0 && a[63] == 0);
  if (z != NULL) fclose(z);
}

static void test_format(void) {
  char buf[256];
  snprintf(buf, sizeof(buf), "%d %ld %s %c %x %%", -7, 9000000000L, "str", 'Q', 255);
  check_str("snprintf ints, long, string, char", buf, "-7 9000000000 str Q ff %");
  snprintf(buf, sizeof(buf), "[%5d|%-5d|%05d]", 42, 42, 42);
  check_str("snprintf widths", buf, "[   42|42   |00042]");
  snprintf(buf, sizeof(buf), "%.2f %g %e", 3.14159, 0.5, 1000.0);
  check_str("snprintf doubles", buf, "3.14 0.5 1.000000e+03");
  snprintf(buf, sizeof(buf), "%zu %lld %llu %hhd", (size_t)123, -5LL, 18446744073709551615ULL,
           (signed char)-1);
  check_str("snprintf size_t, long long", buf, "123 -5 18446744073709551615 -1");
  snprintf(buf, sizeof(buf), "%*d|%.*s", 6, 1, 3, "abcdef");
  check_str("snprintf * width and precision", buf, "     1|abc");
  snprintf(buf, sizeof(buf), "%p", (void*)0x1234);
  check_str("snprintf %p", buf, "0x1234");
  // More arguments than registers: the rest come from the stack.
  snprintf(buf, sizeof(buf), "%d %d %d %d %d %d %d %d %f %f %f %f %f %f %f %f %f %f", 1, 2, 3,
           4, 5, 6, 7, 8, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0);
  check_str("snprintf stack arguments", buf,
            "1 2 3 4 5 6 7 8 1.000000 2.000000 3.000000 4.000000 5.000000 6.000000 7.000000 "
            "8.000000 9.000000 10.000000");
  int n = snprintf(buf, 4, "abcdef");
  check("snprintf truncates and counts", n == 6 && strcmp(buf, "abc") == 0);

  int i = 0;
  double f = 0;
  char word[16] = {0};
  long l = 0;
  int got = sscanf("12 34.5 abc 7000000000", "%d %lf %15s %ld", &i, &f, word, &l);
  check("sscanf", got == 4 && i == 12 && f == 34.5 && strcmp(word, "abc") == 0 &&
                      l == 7000000000L);
}

static void test_snprintf_bounds(void) {
  // Volatile public entry keeps the real guest ABI call in both ELF targets.
  int (*volatile print)(char*, size_t, const char*, ...) = snprintf;
  char input[8193], expected[8206];
  memset(input, 'x', sizeof(input) - 1);
  input[0] = 'A'; input[257] = 'Q'; input[8191] = 'Z'; input[8192] = 0;
  memcpy(expected, input, 8192);
  memcpy(expected + 8192, ":00000123:2.5", 14);
  const size_t capacities[] = {0, 1, 2, 15, 16, 17, 127, 128, 129};
  for (size_t c = 0; c < sizeof(capacities) / sizeof(capacities[0]); ++c) {
    unsigned char guarded[160]; memset(guarded, 0xa5, sizeof(guarded));
    char* output = (char*)guarded + 8;
    size_t capacity = capacities[c], kept = capacity ? capacity - 1 : 0;
    int result = print(output, capacity, "%s:%08d:%.1f", input, 123, 2.5);
    check("bounded snprintf complete count", result == 8205);
    check("bounded snprintf exact retained bytes", memcmp(output, expected, kept) == 0);
    check("bounded snprintf terminator", capacity == 0 || output[kept] == 0);
    int intact = 1;
    for (size_t i = 0; i < sizeof(guarded); ++i) {
      int written = capacity != 0 && i >= 8 && i <= 8 + kept;
      if (!written && guarded[i] != 0xa5) intact = 0;
    }
    check("bounded snprintf byte guards", intact);
  }
  check("sizing snprintf consumes complete guest arguments",
        print(NULL, 0, "%s:%08d:%.1f", input, 123, 2.5) == 8205);
  char complete[8207]; memset(complete, 0x5a, sizeof(complete));
  check("complete snprintf preserves all bytes and final canary",
        print(complete, 8206, "%s:%08d:%.1f", input, 123, 2.5) == 8205 &&
        memcmp(complete, expected, sizeof(expected)) == 0 && complete[8206] == 0x5a);
}

static int scan_stream(FILE* stream, const char* format, ...) {
  va_list args;
  va_start(args, format);
  int result = vfscanf(stream, format, args);
  va_end(args);
  return result;
}

#define SCAN_EIGHT "%d %d %d %d %d %d %d %d "
#define SCAN_VALUES(a, i) \
  &a[i], &a[(i) + 1], &a[(i) + 2], &a[(i) + 3], \
  &a[(i) + 4], &a[(i) + 5], &a[(i) + 6], &a[(i) + 7]
#define SCAN_MANY_ARGS(a) \
  SCAN_VALUES(a, 0), SCAN_VALUES(a, 8), SCAN_VALUES(a, 16), SCAN_VALUES(a, 24)

static void test_scan_many_arguments(void) {
  check("sscanf accepts formats without destinations", sscanf("17%", "%*d%%") == 0);
  const char input[] =
      "1.25 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 "
      "25 26 27 28 29 30 31 32 99 ab 7000000000 2.5!";
  const char format[] = "%Lf " SCAN_EIGHT SCAN_EIGHT SCAN_EIGHT SCAN_EIGHT "%*d %2[ab] %ld %Lf%n";
  int values[32] = {0};
  char letters[3] = {0};
  long wide = 0;
  long double first = 0, last = 0;
  int consumed = -1;
  int count = sscanf(input, format, &first, SCAN_MANY_ARGS(values), letters, &wide, &last,
                     &consumed);
  int ordered = 1;
  for (int i = 0; i < 32; ++i) ordered &= values[i] == i + 1;
  if (count != 36 || !ordered || strcmp(letters, "ab") != 0 || wide != 7000000000L ||
      first != 1.25L || last != 2.5L || consumed != (int)sizeof(input) - 2) {
    printf("SCAN_MANY count=%d ordered=%d letters_ok=%d wide_ok=%d\n", count, ordered,
           strcmp(letters, "ab") == 0, wide == 7000000000L);
    printf("SCAN_MANY first_ok=%d last_ok=%d consumed=%d expected=%d\n",
           first == 1.25L, last == 2.5L, consumed, (int)sizeof(input) - 2);
  }
  check("sscanf assigns more than 24 mixed destinations",
        count == 36 && ordered && strcmp(letters, "ab") == 0 && wide == 7000000000L &&
            first == 1.25L && last == 2.5L && consumed == (int)sizeof(input) - 2);

  char path[] = "gesher-scan-XXXXXX";
  int fd = mkstemp(path);
  FILE* stream = fd >= 0 ? fdopen(fd, "w+") : NULL;
  check("vfscanf fixture opens", stream != NULL);
  if (stream == NULL) {
    if (fd >= 0) {
      close(fd);
      unlink(path);
    }
    return;
  }

  // Only the first 25 integers match. The unread byte and later outputs
  // distinguish a genuine matching failure from an argument-limit error.
  const char partial[] =
      "1.25 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 !";
  int write_result = fputs(partial, stream);
  int seek_result = fseek(stream, 0, SEEK_SET);
  int wrote = write_result >= 0 && seek_result == 0;
  memset(values, 0, sizeof(values));
  first = 0;
  last = 4.5L;
  consumed = -1;
  count = wrote ? scan_stream(stream, format, &first, SCAN_MANY_ARGS(values), letters, &wide,
                              &last, &consumed)
                : -1;
  ordered = 1;
  for (int i = 0; i < 32; ++i) ordered &= values[i] == (i < 25 ? i + 1 : 0);
  int next = fgetc(stream);
  if (count != 26 || !ordered || first != 1.25L || last != 4.5L || consumed != -1 ||
      next != '!') {
    printf("SCAN_PARTIAL write=%d seek=%d count=%d ordered=%d\n",
           write_result, seek_result, count, ordered);
    printf("SCAN_PARTIAL first_ok=%d last_ok=%d consumed=%d next=%d\n",
           first == 1.25L, last == 4.5L, consumed, next);
  }
  check("vfscanf preserves partial assignments and the next unmatched byte",
        count == 26 && ordered && first == 1.25L && last == 4.5L && consumed == -1 &&
            next == '!');
  // The translated direct fscanf entry has its own register/stack bridge.
  rewind(stream);
  memset(values, 0, sizeof(values));
  first = 0;
  last = 4.5L;
  consumed = -1;
  count = fscanf(stream, format, &first, SCAN_MANY_ARGS(values), letters, &wide, &last,
                 &consumed);
  ordered = 1;
  for (int i = 0; i < 32; ++i) ordered &= values[i] == (i < 25 ? i + 1 : 0);
  next = fgetc(stream);
  check("fscanf preserves more than 24 direct destinations and matching failure",
        count == 26 && ordered && first == 1.25L && last == 4.5L && consumed == -1 &&
            next == '!');
  fclose(stream);
  unlink(path);
}

#undef SCAN_MANY_ARGS
#undef SCAN_VALUES
#undef SCAN_EIGHT

// --- errno, files, time ---------------------------------------------------------

static void test_errno_files(void) {
  errno = 0;
  int fd = open("/gesher-no-such-dir/no-such-file", O_RDONLY);
  check("open fails with ENOENT", fd == -1 && errno == ENOENT);
  FILE* out = stdout;
  check("stdout is usable", out != NULL && fwrite("  (fwrite to stdout)\n", 1, 21, out) == 21);
}

static void test_time_math(void) {
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  struct timespec req = {0, 20 * 1000 * 1000};
  nanosleep(&req, NULL);
  clock_gettime(CLOCK_MONOTONIC, &b);
  long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
  check("nanosleep and CLOCK_MONOTONIC", ms >= 15 && b.tv_nsec >= 0 && b.tv_nsec < 1000000000);
  struct timespec rt;
  clock_gettime(CLOCK_REALTIME, &rt);
  check("CLOCK_REALTIME is after 2020", rt.tv_sec > 1577836800);
  check("libm", fabs(sqrt(2.0) * sqrt(2.0) - 2.0) < 1e-12 && fabs(sin(0.0)) < 1e-12 &&
                    fabs(pow(2.0, 10.0) - 1024.0) < 1e-9);
  // nexttoward's long double is binary128 here: a y strictly between x and its
  // neighbour still decides the direction, and equal values return y's sign.
  // (volatile: computed at run time, through the shim.)
  volatile long double above = 1.0L + 0x1p-60L, below = 1.0L - 0x1p-60L, negzero = -0.0L;
  volatile double one = 1.0, zero = 0.0;
  check("nexttoward steps toward a binary128 just above x",
        nexttoward(one, above) == nextafter(1.0, 2.0));
  check("nexttoward steps toward a binary128 just below x",
        nexttoward(one, below) == nextafter(1.0, 0.0));
  check("nexttoward of equal values is y, signed zero included",
        nexttoward(one, 1.0L) == 1.0 && signbit(nexttoward(zero, negzero)));
  check("nexttoward from 0 is the smallest subnormal", nexttoward(zero, 1.0L) == 0x1p-1074);
  check("nexttoward with a NaN is a NaN", isnan(nexttoward(one, (long double)NAN)));
  check("nexttowardf steps toward a binary128 just above x",
        nexttowardf((float)one, above) == nextafterf(1.0f, 2.0f) &&
            nexttowardf((float)one, below) == nextafterf(1.0f, 0.0f));
}

// statfs and its neighbours: imports the shim once lacked, so they were bound
// to stubs that abort when called (Material Files died in statfs from
// libselinux-jni.so). statfs on the working directory and on Android's /data
// (not on the disk: it answers for the volume it would be on, as
// SQLiteGlobal's StatFs("/data") needs), fstatfs on an open file, the xattr
// user.* xattr round trips, unsupported security namespace, an empty mount
// table and mount refused.
// Acquire loads of read-only memory (LocalSend's libflutter: Dart reads its
// write-protected VM isolate heap with LDAR). The arm64 translator's dynarmic
// emits an ordered load as `lock xadd [m], 0`, which faults as a write on a
// read-only page; the translator completes the load instead.
static void test_ldar_readonly(void) {
#if defined(__aarch64__)
  long page = sysconf(_SC_PAGESIZE);
  uint64_t* data = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap for guest acquire loads", data != MAP_FAILED);
  if (data == MAP_FAILED) return;
  const uint64_t v = 0x8899AABBCCDDEEF1ull;
  data[8] = v;
  check("mprotect PROT_READ", mprotect(data, page, PROT_READ) == 0);
  uint64_t x;
  uint32_t w, h, b;
  __asm__ volatile("ldar %0, [%1]" : "=r"(x) : "r"(&data[8]) : "memory");
  __asm__ volatile("ldar %w0, [%1]" : "=r"(w) : "r"(&data[8]) : "memory");
  __asm__ volatile("ldarh %w0, [%1]" : "=r"(h) : "r"(&data[8]) : "memory");
  __asm__ volatile("ldarb %w0, [%1]" : "=r"(b) : "r"(&data[8]) : "memory");
  check("LDAR/LDARH/LDARB of a read-only page",
        x == v && w == (uint32_t)v && h == (uint16_t)v && b == (uint8_t)v);
  check("read-only page unchanged after acquire loads", data[8] == v);
  munmap(data, page);
#endif
}

static void check_xattr_result(const char* what, ssize_t result, int error,
                               ssize_t expected, int expected_error) {
  int okay = result == expected && (expected >= 0 || error == expected_error);
  if (!okay)
    printf("  xattr observation: result=%lld errno=%d expected=%lld error=%d\n",
           (long long)result, error, (long long)expected, expected_error);
  check(what, okay);
}

static void check_xattr_byte(const char* what, ssize_t result, int error, unsigned char value) {
  int okay = result == 1 && value == '1';
  if (!okay)
    printf("  xattr value observation: result=%lld errno=%d byte=%u expected=1/'1'\n",
           (long long)result, error, (unsigned)value);
  check(what, okay);
}

static int xattr_list_contains(const char* list, size_t bytes, const char* name) {
  int found = 0;
  size_t offset = 0;
  while (offset < bytes) {
    const char* end = memchr(list + offset, '\0', bytes - offset);
    if (!end || end == list + offset) return 0;
    if (strcmp(list + offset, name) == 0) found = 1;
    offset = (size_t)(end - list) + 1;
  }
  return found;
}

// These are real user.* operations on a newly created regular file. Keep this
// sequence independent of the Windows-only unsupported-namespace checks so it
// also serves as an unmodified Linux syscall reference.
static void test_user_xattrs(const char* path, int fd) {
  char value[16] = {0};
  errno = 0;
  ssize_t result = fgetxattr(fd, "user.x", value, sizeof(value));
  int error = errno;
  check_xattr_result("fresh fgetxattr reports missing attribute", result, error, -1, ENODATA);

  errno = 0;
  result = fsetxattr(fd, "user.x", "1", 1, 0);
  error = errno;
  check_xattr_result("fsetxattr stores user.x", result, error, 0, 0);
  errno = 0;
  result = fgetxattr(fd, "user.x", value, sizeof(value));
  error = errno;
  check_xattr_result("fgetxattr reads one stored byte", result, error, 1, 0);
  check_xattr_byte("fgetxattr preserves the exact value", result, error, (unsigned char)value[0]);

  errno = 0;
  result = setxattr(path, "user.inode_cache", "1", 1, 0);
  error = errno;
  check_xattr_result("setxattr stores user.inode_cache", result, error, 0, 0);
  memset(value, 0, sizeof(value));
  errno = 0;
  result = getxattr(path, "user.inode_cache", value, sizeof(value));
  error = errno;
  check_xattr_result("getxattr reads one stored byte", result, error, 1, 0);
  check_xattr_byte("getxattr preserves the exact value", result, error, (unsigned char)value[0]);

  errno = 0;
  result = lsetxattr(path, "user.x", "1", 1, 0);
  error = errno;
  check_xattr_result("lsetxattr updates the regular file", result, error, 0, 0);
  memset(value, 0, sizeof(value));
  errno = 0;
  result = lgetxattr(path, "user.x", value, sizeof(value));
  error = errno;
  check_xattr_result("lgetxattr reads one stored byte", result, error, 1, 0);
  check_xattr_byte("lgetxattr preserves the exact value", result, error, (unsigned char)value[0]);

  char list[64];
  errno = 0;
  result = llistxattr(path, list, sizeof(list));
  error = errno;
  int bounded = result > 0 && (size_t)result <= sizeof(list);
  if (!bounded) printf("  xattr list observation: result=%lld errno=%d capacity=%zu\n",
                       (long long)result, error, sizeof(list));
  check("llistxattr returns a bounded name list", bounded);
  int contains = bounded && xattr_list_contains(list, (size_t)result, "user.x") &&
      xattr_list_contains(list, (size_t)result, "user.inode_cache");
  if (!contains) printf("  xattr list membership: result=%lld errno=%d expected=user.x,user.inode_cache\n",
                        (long long)result, error);
  check("llistxattr contains both exact names in either order", contains);

  errno = 0;
  result = removexattr(path, "user.x");
  error = errno;
  check_xattr_result("removexattr removes user.x", result, error, 0, 0);
  errno = 0;
  result = getxattr(path, "user.x", value, sizeof(value));
  error = errno;
  check_xattr_result("removed attribute reports ENODATA", result, error, -1, ENODATA);
}

static void test_statfs(void) {
  char cwd[1024];
  struct statfs st;
  memset(&st, 0, sizeof(st));
  int ok = getcwd(cwd, sizeof(cwd)) != NULL && statfs(cwd, &st) == 0;
  check("statfs(cwd)", ok);
  check("statfs: f_bsize > 0, f_blocks > 0", ok && st.f_bsize > 0 && st.f_blocks > 0);
  check("statfs: free <= total, an ext4 f_type",
        ok && st.f_bfree <= st.f_blocks && st.f_bavail <= st.f_blocks && st.f_type == 0xEF53);
  struct statfs data;
  memset(&data, 0, sizeof(data));
  check("statfs(\"/data\"): f_bsize > 0, f_blocks > 0",
        statfs("/data", &data) == 0 && data.f_bsize > 0 && data.f_blocks > 0);
  struct statfs64 st64;
  memset(&st64, 0, sizeof(st64));
  check("statfs64(cwd)", ok && statfs64(cwd, &st64) == 0 && st64.f_bsize == st.f_bsize &&
                             st64.f_blocks == st.f_blocks);

  char tmp[1100];
  int length = snprintf(tmp, sizeof(tmp), "%s/libc_test_statfs_XXXXXX", ok ? cwd : ".");
  int bounded = length > 0 && (size_t)length < sizeof(tmp);
  check("bounded statfs/xattr fixture path", bounded);
  int fd = bounded ? mkstemp(tmp) : -1;
  check("mkstemp creates an owned fresh xattr file", fd >= 0);
  struct statfs fst;
  memset(&fst, 0, sizeof(fst));
  check("fstatfs(an open file)",
        fd >= 0 && fstatfs(fd, &fst) == 0 && fst.f_bsize > 0 && fst.f_blocks > 0);
  if (fd >= 0) {
    test_user_xattrs(tmp, fd);
    // The namespace is unsupported on an otherwise valid, existing file.
    char value[16];
    errno = 0;
    ssize_t result = getxattr(tmp, "security.selinux", value, sizeof(value));
    int error = errno;
    check_xattr_result("getxattr security.selinux stays unsupported", result, error, -1, ENOTSUP);
    errno = 0;
    result = lgetxattr(tmp, "security.selinux", value, sizeof(value));
    error = errno;
    check_xattr_result("lgetxattr security.selinux stays unsupported", result, error, -1, ENOTSUP);
    check("close the owned statfs/xattr fixture", close(fd) == 0);
    check("unlink the owned statfs/xattr fixture", unlink(tmp) == 0);
  }

  FILE* mounts = setmntent("/proc/mounts", "re");
  check("setmntent(/proc/mounts) opens a stream", mounts != NULL);
  check("getmntent: no entries", mounts == NULL || getmntent(mounts) == NULL);
  if (mounts != NULL) check("endmntent", endmntent(mounts) == 1);
  errno = 0;
  check("mount fails with EPERM",
        mount("none", "/gesher-no-such-dir", "tmpfs", 0, NULL) == -1 && errno == EPERM);
}

// Android's system CA directory under its Android names (compat/bionic/
// system_cacerts.h, docs/network.md): what Dart's dart:io and BoringSSL's
// by-dir lookup do with it. Checked when GESHER_TEST_SYSTEM_CACERTS=1 (the
// x86-64 track sets it when cacerts\ is next to elf_load_test.exe); otherwise
// a missing directory is reported, not failed.
static int is_cert_name(const char* name) {
  for (int i = 0; i < 8; ++i) {
    char c = name[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
  }
  return strcmp(name + 8, ".0") == 0;
}

static int file_is_pem(const char* path) {
  FILE* f = fopen(path, "r");
  if (f == NULL) return 0;
  static char buf[65536];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  return n > 0 && strstr(buf, "-----BEGIN CERTIFICATE-----") != NULL;
}

static void test_system_cacerts(void) {
  static const char kDir[] = "/system/etc/security/cacerts";
  static const char kApex[] = "/apex/com.android.conscrypt/cacerts";
  const char* strict_env = getenv("GESHER_TEST_SYSTEM_CACERTS");
  int strict = strict_env != NULL && strcmp(strict_env, "1") == 0;
  struct stat st;
  errno = 0;
  int is_dir = stat(kDir, &st) == 0 && S_ISDIR(st.st_mode);
  if (!is_dir && !strict) {
    printf("  INFO  %s: not found (errno %d); GESHER_TEST_SYSTEM_CACERTS unset, not checked\n",
           kDir, errno);
    return;
  }
  check("stat(/system/etc/security/cacerts): a directory", is_dir);
  struct stat64 st64;
  check("fstatat64(AT_FDCWD, cacerts, 0): a directory (Dart)",
        fstatat64(AT_FDCWD, kDir, &st64, 0) == 0 && S_ISDIR(st64.st_mode));
  check("lstat(cacerts/): a directory", lstat("/system/etc/security/cacerts/", &st) == 0 &&
                                            S_ISDIR(st.st_mode));

  char name[256] = "";
  DIR* d = opendir(kDir);
  check("opendir(/system/etc/security/cacerts)", d != NULL);
  if (d != NULL) {
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
      if (strlen(e->d_name) == 10 && is_cert_name(e->d_name)) {
        snprintf(name, sizeof(name), "%s", e->d_name);
        break;
      }
    }
    closedir(d);
  }
  check("cacerts has a <subject hash>.0 entry", name[0] != '\0');
  if (name[0] == '\0') return;

  char path[512];
  snprintf(path, sizeof(path), "%s/%s", kDir, name);
  check("stat(cacerts/<hash>.0): a regular file", stat(path, &st) == 0 && S_ISREG(st.st_mode));
  check("fopen+fread(cacerts/<hash>.0): PEM (BoringSSL by-dir)", file_is_pem(path));
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  check("open(cacerts/<hash>.0)", fd >= 0);
  if (fd >= 0) close(fd);

  // The Conscrypt APEX's name (newer Dart probes it first) is the same directory.
  d = opendir(kApex);
  int apex_entry = 0;
  if (d != NULL) {
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
      if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
        apex_entry = 1;
        break;
      }
    }
    closedir(d);
  }
  check("opendir(/apex/com.android.conscrypt/cacerts): has entries", apex_entry);
  snprintf(path, sizeof(path), "%s/%s", kApex, name);
  check("fopen(/apex/.../cacerts/<hash>.0): PEM", file_is_pem(path));

  // Nothing escapes the directory, and only that exact name maps.
  errno = 0;
  check("stat(cacerts/../cacerts) fails with ENOENT",
        stat("/system/etc/security/cacerts/../cacerts", &st) == -1 && errno == ENOENT);
  errno = 0;
  check("stat(cacerts/..\cacerts) fails with ENOENT",
        stat("/system/etc/security/cacerts/..\cacerts", &st) == -1 && errno == ENOENT);
  snprintf(path, sizeof(path), "%s/%s:x", kDir, name);
  errno = 0;
  check("fopen(cacerts/<hash>.0:x) fails with ENOENT", fopen(path, "r") == NULL && errno == ENOENT);
  errno = 0;
  check("open(cacerts/NUL) fails with ENOENT",
        open("/system/etc/security/cacerts/NUL", O_RDONLY) == -1 && errno == ENOENT);
  check("stat(/system/etc/security/cacertsX) is not mapped",
        stat("/system/etc/security/cacertsX", &st) == -1);
}

static int compare_ints(const void* a, const void* b) {
  return *(const int*)a - *(const int*)b;
}

static void test_qsort(void) {
  int v[] = {5, 3, 9, 1, 7, 2, 8};
  qsort(v, 7, sizeof(int), compare_ints);
  int sorted = 1;
  for (int i = 1; i < 7; ++i) sorted &= v[i - 1] <= v[i];
  check("qsort with a .so comparator", sorted);
  int key = 7;
  check("bsearch", bsearch(&key, v, 7, sizeof(int), compare_ints) != NULL);
}

#include "search_test.inc"
#include "pthread_cleanup_test.inc"

// --- pthread ----------------------------------------------------------------------

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static long g_counter = 0;

static void* add_many(void* arg) {
  for (int i = 0; i < 10000; ++i) {
    pthread_mutex_lock(&g_mutex);
    ++g_counter;
    pthread_mutex_unlock(&g_mutex);
  }
  return arg;
}

static pthread_mutex_t g_cv_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_stage = 0;

static void* ping(void* arg) {
  (void)arg;
  pthread_mutex_lock(&g_cv_mutex);
  while (g_stage != 1) pthread_cond_wait(&g_cv, &g_cv_mutex);
  g_stage = 2;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_cv_mutex);
  return NULL;
}

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_once_runs = 0;
static void once_init(void) { ++g_once_runs; }

static pthread_key_t g_key;
static int g_key_dtor_runs = 0;
static void key_dtor(void* value) {
  if (value == (void*)0x42) __atomic_fetch_add(&g_key_dtor_runs, 1, __ATOMIC_SEQ_CST);
}

static void* key_thread(void* arg) {
  pthread_once(&g_once, once_init);
  pthread_setspecific(g_key, (void*)0x42);
  return pthread_getspecific(g_key) == (void*)0x42 ? arg : NULL;
}

static pthread_mutex_t g_rec;
static void* try_rec(void* arg) {
  (void)arg;
  return (void*)(intptr_t)pthread_mutex_trylock(&g_rec);
}

static void test_pthread(void) {
  pthread_t t[4];
  for (int i = 0; i < 4; ++i) pthread_create(&t[i], NULL, add_many, (void*)(intptr_t)(i + 1));
  int rets_ok = 1;
  for (int i = 0; i < 4; ++i) {
    void* ret = NULL;
    pthread_join(t[i], &ret);
    rets_ok &= ret == (void*)(intptr_t)(i + 1);
  }
  check("4 threads, mutex-protected counter", g_counter == 40000);
  check("pthread_join returns the thread's value", rets_ok);

  pthread_t p;
  pthread_create(&p, NULL, ping, NULL);
  pthread_mutex_lock(&g_cv_mutex);
  g_stage = 1;
  pthread_cond_broadcast(&g_cv);
  while (g_stage != 2) pthread_cond_wait(&g_cv, &g_cv_mutex);
  pthread_mutex_unlock(&g_cv_mutex);
  pthread_join(p, NULL);
  check("condition variable handshake", g_stage == 2);

  pthread_key_create(&g_key, key_dtor);
  pthread_t k[3];
  int key_ok = 1;
  for (int i = 0; i < 3; ++i) pthread_create(&k[i], NULL, key_thread, (void*)1);
  for (int i = 0; i < 3; ++i) {
    void* ret = NULL;
    pthread_join(k[i], &ret);
    key_ok &= ret == (void*)1;
  }
  check("pthread_once runs once", g_once_runs == 1);
  check("thread-specific values", key_ok && pthread_getspecific(g_key) == NULL);
  check("key destructors run at thread exit", g_key_dtor_runs == 3);

  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&g_rec, &attr);
  int rec_ok = pthread_mutex_lock(&g_rec) == 0 && pthread_mutex_lock(&g_rec) == 0;
  pthread_t r;
  void* other = NULL;
  pthread_create(&r, NULL, try_rec, NULL);
  pthread_join(r, &other);
  rec_ok &= other == (void*)(intptr_t)EBUSY;
  rec_ok &= pthread_mutex_unlock(&g_rec) == 0 && pthread_mutex_unlock(&g_rec) == 0;
  rec_ok &= pthread_mutex_trylock(&g_rec) == 0 && pthread_mutex_unlock(&g_rec) == 0;
  check("recursive mutex", rec_ok);

  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_nsec += 30 * 1000 * 1000;
  if (deadline.tv_nsec >= 1000000000) {
    deadline.tv_sec += 1;
    deadline.tv_nsec -= 1000000000;
  }
  pthread_mutex_lock(&g_cv_mutex);
  int tw = pthread_cond_timedwait(&g_cv, &g_cv_mutex, &deadline);
  pthread_mutex_unlock(&g_cv_mutex);
  check("pthread_cond_timedwait times out", tw == ETIMEDOUT);
  check("pthread_self is stable", pthread_equal(pthread_self(), pthread_self()));
}

// --- libdl and liblog -------------------------------------------------------------

static int phdr_found = 0;
static char phdr_name[4096];
static int phdr_callback(struct dl_phdr_info* info, size_t size, void* data) {
  (void)size;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD) continue;
    uintptr_t start = info->dlpi_addr + ph->p_vaddr;
    if ((uintptr_t)data >= start && (uintptr_t)data < start + ph->p_memsz) {
      phdr_found = 1;
      snprintf(phdr_name, sizeof(phdr_name), "%s", info->dlpi_name ? info->dlpi_name : "");
      return 1;
    }
  }
  return 0;
}

int gesher_selftest(void);

// bionic names a loaded object by its file's realpath in dladdr's dli_fname and
// dl_iterate_phdr's dlpi_name (soinfo::get_realpath). Apps build the paths of
// their other libraries from it: Gecko's FFVPXRuntimeLinker takes dladdr(malloc)
// (libmozglue.so's), replaces the file name with libmozavcodec.so and opens that.
static void test_dl_paths(const Dl_info* info) {
  const char* path = info->dli_fname;
  check("dladdr's dli_fname is an absolute path", path != NULL && path[0] == '/');
  struct stat st;
  check("dladdr's dli_fname is the library's file",
        path != NULL && stat(path, &st) == 0 && S_ISREG(st.st_mode));
  check_str("dl_iterate_phdr's dlpi_name is the same path", phdr_name, path != NULL ? path : "");
  // The directory of that path is where the library's file is: the file name
  // built from it (as Gecko builds libmozavcodec.so's) opens the same object.
  char sibling[4096];
  const char* slash = path != NULL ? strrchr(path, '/') : NULL;
  int built = slash != NULL &&
              snprintf(sibling, sizeof(sibling), "%.*s/%s", (int)(slash - path), path, slash + 1) <
                  (int)sizeof(sibling);
  void* self = built ? dlopen(sibling, RTLD_NOW) : NULL;
  check("dlopen of the path built from dli_fname's directory opens the library",
        self != NULL && dlsym(self, "gesher_selftest") == (void*)gesher_selftest);
}

static void test_random_state(void) {
  typedef char* (*init_fn)(unsigned, char*, size_t);
  typedef char* (*set_fn)(char*);
  init_fn initialize = (init_fn)dlsym(RTLD_DEFAULT, "initstate");
  set_fn select_state = (set_fn)dlsym(RTLD_DEFAULT, "setstate");
  check("initstate/setstate are real exports", initialize != NULL && select_state != NULL);
  if (initialize == NULL || select_state == NULL) return;
  uint32_t first[32], second[64];
  char* original = initialize(1, (char*)first, sizeof(first));
  check("BSD random known seed-1 sequence", original != NULL
      && random() == 1804289383L && random() == 846930886L);
  char* previous = initialize(99, (char*)second, sizeof(second));
  check("initstate returns previous caller state", previous == (char*)first);
  random(); random();
  check("setstate resumes independent sequence", select_state((char*)first) == (char*)second
      && random() == 1681692777L);
  check("setstate of current buffer preserves cursor", select_state((char*)first) == (char*)first
      && random() == 1714636915L);
  srandom(1);
  check("srandom reseeds selected state", random() == 1804289383L);
  errno = 0;
  check("initstate rejects short buffer", initialize(5, (char*)second, 7) == NULL && errno == EINVAL
      && random() == 846930886L);
  uint32_t invalid = 0x7fffffff;
  errno = 0;
  check("setstate rejects invalid cursor without mutation", select_state((char*)&invalid) == NULL
      && errno == EINVAL && random() == 1681692777L);
  const size_t sizes[] = {8, 32, 64, 128, 256};
  for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]); ++i) {
    uint32_t guarded[66];
    memset(guarded, 0xa5, sizeof(guarded));
    initialize(7, (char*)&guarded[1], sizes[i]);
    long sample = random();
    srandom(7);
    check("random state size reseeds deterministically", random() == sample);
    check("random state keeps buffer canaries", guarded[0] == 0xa5a5a5a5u
        && guarded[1 + sizes[i]/sizeof(uint32_t)] == 0xa5a5a5a5u);
    // Do not retain the loop's caller-owned stack buffer after its scope ends.
    select_state(original);
  }
  select_state(original);
}

static void test_dl(void) {
  void* self = dlsym(RTLD_DEFAULT, "gesher_selftest");
  check("dlsym(RTLD_DEFAULT) finds the library's export", self == (void*)gesher_selftest);
  check("dlsym of a missing symbol fails", dlsym(RTLD_DEFAULT, "gesher_no_such") == NULL &&
                                               dlerror() != NULL);
  dl_iterate_phdr(phdr_callback, (void*)gesher_selftest);
  check("dl_iterate_phdr reports this library", phdr_found);
  Dl_info info;
  check("dladdr names the library", dladdr((void*)gesher_selftest, &info) != 0 &&
                                        strstr(info.dli_fname, "libc_test") != NULL);
  test_dl_paths(&info);
  __android_log_print(ANDROID_LOG_INFO, "gesher", "liblog: %s %d", "formatted", 42);
  check("__android_log_print", 1);
  test_random_state();

  // Apps such as VLC forward a redirected stderr pipe to liblog. Liblog must
  // retain its original output destination rather than echoing into that pipe.
  int capture[2] = {-1, -1};
  int saved = dup(STDERR_FILENO);
  int ready = saved >= 0 && pipe(capture) == 0;
  int redirected = ready && dup2(capture[1], STDERR_FILENO) == STDERR_FILENO;
  int logged = redirected ? __android_log_write(ANDROID_LOG_ERROR, "gesher",
      "liblog keeps its original sink after app dup2") : -1;
  int restored = saved >= 0 && dup2(saved, STDERR_FILENO) == STDERR_FILENO;
  if (saved >= 0) close(saved);
  if (capture[1] >= 0) close(capture[1]);
  char echoed[256];
  ssize_t count = -1;
  if (capture[0] >= 0) {
    // Bound this diagnostic even if restoration fails.
    int flags = fcntl(capture[0], F_GETFL);
    if (flags >= 0 && fcntl(capture[0], F_SETFL, flags | O_NONBLOCK) == 0) {
      count = read(capture[0], echoed, sizeof(echoed));
    }
    close(capture[0]);
  }
  check("liblog bypasses app stderr redirection", redirected && logged > 0 && restored && count == 0);
}

__attribute__((visibility("default"))) int gesher_selftest(void) {
  printf("libc_test: bionic libc through the shim\n");
  failures += BionicSignalRangeContracts();
  failures += BionicTgkillContracts();
  test_memory();
  test_allocation_contracts();
  test_system_contracts();
  test_socket_control_contracts();
  test_socket_timeout_contracts();
  test_directory_contracts();
  test_scandir_sort_contracts();
  test_semaphore_contracts();
  test_file_allocation_contracts();
  test_positioned_io_contracts();
  test_memfd_contracts();
  test_utc_time_contracts();
  test_pthread_key_contracts();
  test_poll_timeout_contracts();
  test_addrinfo_contracts();
  test_ordinary_os_contracts();
  test_sendfile_contracts();
  test_freopen_mode_contracts();
  test_file_description_contracts();
  test_stdio_ofd_contracts();
  test_stdio_scan_contracts();
  test_statvfs_contracts();
  test_sleep_contracts();
  test_timerfd_syscalls();
  test_strings();
  test_memmem_contracts();
  test_memrchr_contracts(memrchr, (memrchr_checked_function)dlsym(RTLD_DEFAULT, "__memrchr_chk"));
  test_fnmatch();
  test_regex_scaling_contracts(regcomp, regexec, regfree);
  test_getrlimit_fault();
  test_ctype_table();
  test_urandom_stdio();
  test_stream_device_contracts();
  test_format();
  test_snprintf_bounds();
  test_scan_many_arguments();
  test_errno_files();
  test_statfs();
  test_system_cacerts();
  test_ldar_readonly();
  test_time_math();
  test_qsort();
  test_search();
  test_pthread();
  test_pthread_clock_contracts();
  test_pthread_cleanup();
  test_tgnet_event_loop();
  test_epoll_nested();
  test_event_loop_contracts();
  test_epoll_readiness_contracts();
  test_dl();
  if (failures == 0) {
    printf("libc_test: all passed\n");
  } else {
    printf("libc_test: %d check(s) failed\n", failures);
  }
  fflush(stdout);
  return failures;
}
