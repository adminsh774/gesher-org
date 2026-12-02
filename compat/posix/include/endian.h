// gesher-base: <endian.h>, Linux's byte-order conversions. Darwin has no
// <endian.h> (its equivalents live in <machine/endian.h> and
// <libkern/OSByteOrder.h>); the guest is little-endian (x86-64 and arm64).
#pragma once

#include <stdint.h>

#undef __LITTLE_ENDIAN
#define __LITTLE_ENDIAN 1234
#undef __BIG_ENDIAN
#define __BIG_ENDIAN 4321
#undef __PDP_ENDIAN
#define __PDP_ENDIAN 3412
#undef __BYTE_ORDER
#define __BYTE_ORDER __LITTLE_ENDIAN

#undef LITTLE_ENDIAN
#define LITTLE_ENDIAN __LITTLE_ENDIAN
#undef BIG_ENDIAN
#define BIG_ENDIAN __BIG_ENDIAN
#undef PDP_ENDIAN
#define PDP_ENDIAN __PDP_ENDIAN
#undef BYTE_ORDER
#define BYTE_ORDER __BYTE_ORDER

#define __bswap_16(x) __builtin_bswap16(x)
#define __bswap_32(x) __builtin_bswap32(x)
#define __bswap_64(x) __builtin_bswap64(x)

#ifdef __cplusplus
extern "C" {
#endif

static inline uint16_t htobe16(uint16_t x) { return __builtin_bswap16(x); }
static inline uint16_t htole16(uint16_t x) { return x; }
static inline uint16_t be16toh(uint16_t x) { return __builtin_bswap16(x); }
static inline uint16_t le16toh(uint16_t x) { return x; }
static inline uint32_t htobe32(uint32_t x) { return __builtin_bswap32(x); }
static inline uint32_t htole32(uint32_t x) { return x; }
static inline uint32_t be32toh(uint32_t x) { return __builtin_bswap32(x); }
static inline uint32_t le32toh(uint32_t x) { return x; }
static inline uint64_t htobe64(uint64_t x) { return __builtin_bswap64(x); }
static inline uint64_t htole64(uint64_t x) { return x; }
static inline uint64_t be64toh(uint64_t x) { return __builtin_bswap64(x); }
static inline uint64_t le64toh(uint64_t x) { return x; }

#ifdef __cplusplus
}
#endif
