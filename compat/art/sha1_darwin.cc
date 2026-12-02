// Gesher: SHA-1 for dex2oat's build IDs (see include/openssl/sha.h),
// implemented over CommonCrypto on Darwin (the BCrypt variant is
// sha1_bcrypt.cc).

#include <openssl/sha.h>

#include <CommonCrypto/CommonDigest.h>

#include <cstdlib>

extern "C" {

int SHA1_Init(SHA_CTX* sha) {
  CC_SHA1_CTX* ctx = static_cast<CC_SHA1_CTX*>(std::malloc(sizeof(CC_SHA1_CTX)));
  if (ctx == nullptr) {
    sha->hash = nullptr;
    return 0;
  }
  if (CC_SHA1_Init(ctx) != 1) {
    std::free(ctx);
    sha->hash = nullptr;
    return 0;
  }
  sha->hash = ctx;
  return 1;
}

int SHA1_Update(SHA_CTX* sha, const void* data, size_t len) {
  if (sha->hash == nullptr) return 0;
  const uint8_t* p = static_cast<const uint8_t*>(data);
  while (len > 0) {
    CC_LONG n = len > 0x40000000u ? 0x40000000u : static_cast<CC_LONG>(len);
    if (CC_SHA1_Update(static_cast<CC_SHA1_CTX*>(sha->hash), p, n) != 1) return 0;
    p += n;
    len -= n;
  }
  return 1;
}

int SHA1_Final(uint8_t out[SHA_DIGEST_LENGTH], SHA_CTX* sha) {
  if (sha->hash == nullptr) return 0;
  int ok = CC_SHA1_Final(out, static_cast<CC_SHA1_CTX*>(sha->hash)) == 1;
  std::free(sha->hash);
  sha->hash = nullptr;
  return ok;
}

}  // extern "C"
