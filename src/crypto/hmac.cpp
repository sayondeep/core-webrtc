#include "crypto/hmac.h"

#include <cstring>

namespace wr {

Sha1::Digest hmac_sha1(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len) {
  // 1. K' — the key normalised to exactly one block (64 bytes).
  uint8_t k0[Sha1::kBlockSize] = {0};
  if (key_len > Sha1::kBlockSize) {
    Sha1::Digest kh = Sha1::hash(key, key_len);  // long keys are hashed first
    std::memcpy(k0, kh.data(), kh.size());
  } else {
    std::memcpy(k0, key, key_len);               // short keys are zero-padded
  }

  // 2. Inner and outer pads.
  uint8_t ipad[Sha1::kBlockSize], opad[Sha1::kBlockSize];
  for (size_t i = 0; i < Sha1::kBlockSize; i++) {
    ipad[i] = k0[i] ^ 0x36;
    opad[i] = k0[i] ^ 0x5c;
  }

  // 3. inner = SHA1(ipad || msg)
  Sha1 inner;
  inner.update(ipad, sizeof ipad);
  inner.update(msg, msg_len);
  Sha1::Digest inner_hash = inner.finish();

  // 4. outer = SHA1(opad || inner)
  Sha1 outer;
  outer.update(opad, sizeof opad);
  outer.update(inner_hash.data(), inner_hash.size());
  return outer.finish();
}

}  // namespace wr
