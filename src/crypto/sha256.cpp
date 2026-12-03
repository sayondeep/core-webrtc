#include "crypto/sha256.h"

#include "crypto/psa_init.h"
#include "psa/crypto.h"

namespace wr {

bool Sha256::hash(const uint8_t* data, size_t len, Digest& out) {
  if (!crypto_init()) return false;
  static const uint8_t nothing = 0;  // a valid pointer for the empty message
  size_t written = 0;
  psa_status_t st = psa_hash_compute(PSA_ALG_SHA_256, data ? data : &nothing, len, out.data(), out.size(), &written);
  return st == PSA_SUCCESS && written == kDigestSize;
}

}  // namespace wr
