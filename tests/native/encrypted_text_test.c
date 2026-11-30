// An x86-64 library whose code is encrypted in place, as IBM Trusteer's
// libtaz_full.so is (issue #510, ADR 0084). Built by native-libs.yml as
// encrypted_text.so: tests/native/encrypt_text.py encrypts its .text after
// linking, at its own size; elf_load_test calls gesher_selftest().
//
// init_array[0] is a plaintext initializer in a small section of its own
// (.tsotext, as libtaz's): it makes .text read-write-execute (the range ends
// in its own page), decrypts it into a heap buffer, copies it back only if
// its checksum verifies (any rewritten byte fails it), and makes it
// read-execute again. The next initializer is in .text: if the loader had
// changed a byte of the ciphertext, it would jump into ciphertext, which is
// the crash of #510. The decrypted functions read %fs:0x28 (stack protector)
// and %fs:0 (the thread pointer): they are rewritten as they first run.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define TSO __attribute__((section(".tsotext"), noinline))

// Filled in by encrypt_text.py: .text relative to this structure, its size,
// the key and the CRC-32 of the plaintext.
struct tso_params {
    uint64_t magic;
    int64_t text_rel;
    uint64_t text_size;
    uint64_t key;
    uint64_t crc;
};
__attribute__((used, visibility("default")))
struct tso_params gesher_tso_params = {0x5453454E43525950ull /* "PYRCNEST" */, 0, 0, 0, 0};

enum { kNotRun, kNoMprotect, kDecrypted, kCorrupt, kNotEncrypted };
static volatile int tso_state;
static void* volatile tso_thread_pointer;
static volatile int after_unpack_ran;
static void* volatile text_thread_pointer;

static TSO uint32_t tso_crc32(const uint8_t* p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
    }
    return ~crc;
}

// xorshift64*: one 64-bit keystream word per 8 bytes.
static TSO void tso_xor(uint8_t* out, const uint8_t* in, size_t n, uint64_t s) {
    uint64_t k = 0;
    for (size_t i = 0; i < n; ++i) {
        if (i % 8 == 0) {
            s ^= s >> 12;
            s ^= s << 25;
            s ^= s >> 27;
            k = s * 0x2545F4914F6CDD1Dull;
        }
        out[i] = in[i] ^ (uint8_t)(k >> (8 * (i % 8)));
    }
}

static TSO __attribute__((constructor(101))) void tso_unpack(void) {
    volatile char frame[32];  // a stack guard (%fs:0x28) in the initializer too
    frame[0] = 1;
    tso_thread_pointer = __builtin_thread_pointer();
    struct tso_params* p = &gesher_tso_params;
    if (p->text_size == 0) {
        tso_state = kNotEncrypted;
        return;
    }
    uint8_t* text = (uint8_t*)p + p->text_rel;
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    const uintptr_t lo = (uintptr_t)text & ~(page - 1);
    const size_t len = (uintptr_t)text + p->text_size - lo;
    if (mprotect((void*)lo, len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        tso_state = kNoMprotect;
        return;
    }
    uint8_t* plain = malloc(p->text_size);
    if (plain != NULL) {
        tso_xor(plain, text, p->text_size, p->key);
        if (tso_crc32(plain, p->text_size) == (uint32_t)p->crc) {
            memcpy(text, plain, p->text_size);
            tso_state = kDecrypted;
        } else {
            tso_state = kCorrupt;  // silently left encrypted, as libtaz does
        }
        free(plain);
    }
    mprotect((void*)lo, len, PROT_READ | PROT_EXEC);
    (void)frame[0];
}

// --- .text: encrypted in the file -------------------------------------------

__attribute__((constructor)) static void after_unpack(void) {
    after_unpack_ran = 1;
    text_thread_pointer = __builtin_thread_pointer();
}

static void escape(volatile char* p) { __asm__ volatile("" : : "r"(p) : "memory"); }

// Dense code with FDEs and a stack guard each: sum of (char)(x + j) * weight.
#define WEIGHT(n) ((n) % 7 + 1)
#define DEFINE_FN(n)                                                        \
    __attribute__((noinline)) static int fn##n(int x) {                     \
        volatile char buf[40 + (n) % 8];                                    \
        for (int j = 0; j < (int)sizeof(buf); ++j) buf[j] = (char)(x + j);  \
        escape(buf);                                                        \
        int s = 0;                                                          \
        for (int j = 0; j < (int)sizeof(buf); ++j) s += buf[j] * WEIGHT(n); \
        return s ^ (n);                                                     \
    }
#define D8(b) DEFINE_FN(b##0) DEFINE_FN(b##1) DEFINE_FN(b##2) DEFINE_FN(b##3) \
              DEFINE_FN(b##4) DEFINE_FN(b##5) DEFINE_FN(b##6) DEFINE_FN(b##7)
D8(1) D8(2) D8(3) D8(4) D8(5) D8(6) D8(7) D8(8)
D8(9) D8(10) D8(11) D8(12) D8(13) D8(14) D8(15) D8(16)
#define E8(b) {fn##b##0, b##0}, {fn##b##1, b##1}, {fn##b##2, b##2}, {fn##b##3, b##3}, \
              {fn##b##4, b##4}, {fn##b##5, b##5}, {fn##b##6, b##6}, {fn##b##7, b##7},
static const struct {
    int (*fn)(int);
    int n;
} kFns[] = {E8(1) E8(2) E8(3) E8(4) E8(5) E8(6) E8(7) E8(8)
            E8(9) E8(10) E8(11) E8(12) E8(13) E8(14) E8(15) E8(16)};

// --- .tsotext: checks that do not depend on .text being decrypted ------------

static TSO int tso_expected(int n, int x) {
    const int size = 40 + n % 8;
    int s = 0;
    for (int j = 0; j < size; ++j) s += (char)(x + j) * WEIGHT(n);
    return s ^ n;
}

static int failures;
static TSO void check(const char* name, int ok) {
    printf("encrypted_text: %s %s\n", name, ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
}

TSO __attribute__((visibility("default"))) int gesher_selftest(void) {
    check("the library is encrypted in place", tso_state != kNotEncrypted);
    check("init_array[0] decrypted .text and its checksum verified", tso_state == kDecrypted);
    check("the next initializer, in decrypted .text, ran", after_unpack_ran);
    if (tso_state == kDecrypted) {
        int wrong = 0;
        for (size_t i = 0; i < sizeof(kFns) / sizeof(kFns[0]); ++i) {
            for (int x = 0; x < 300; x += 97) wrong += kFns[i].fn(x) != tso_expected(kFns[i].n, x);
        }
        check("128 decrypted functions with stack guards return their values", wrong == 0);
    }
    check("%fs:0 in the initializer and in decrypted code is the thread pointer",
          tso_thread_pointer != NULL && text_thread_pointer == tso_thread_pointer);
    if (failures == 0) printf("encrypted_text: all passed\n");
    return failures;
}
