#include "crypto/hmac.h"

#include <cstring>
#include <vector>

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

// The same four steps with SHA-256. Our SHA-256 (from the library) hashes one
// buffer at a time, so each hash input is put together in a buffer first.
// The messages here are short (the PRF's are under 200 bytes).
bool hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len, Sha256::Digest& out) {
  // 1. K' — the key normalised to one block (64 bytes, like SHA-1's).
  uint8_t k0[Sha256::kBlockSize] = {0};
  if (key_len > Sha256::kBlockSize) {
    Sha256::Digest kh;
    bool hashed = Sha256::hash(key, key_len, kh);       // long keys are hashed first
    std::memcpy(k0, kh.data(), kh.size());
    volatile uint8_t* vk = kh.data();                    // kh is key material too
    for (size_t i = 0; i < kh.size(); i++) vk[i] = 0;
    if (!hashed) return false;
  } else if (key_len > 0) {
    std::memcpy(k0, key, key_len);                       // short keys are zero-padded
  }

  // 2.+3. inner = SHA256((K' ^ ipad) || msg)
  std::vector<uint8_t> buf(Sha256::kBlockSize + (msg_len > Sha256::kDigestSize ? msg_len : Sha256::kDigestSize));
  for (size_t i = 0; i < Sha256::kBlockSize; i++) buf[i] = k0[i] ^ 0x36;
  if (msg_len > 0) std::memcpy(buf.data() + Sha256::kBlockSize, msg, msg_len);
  Sha256::Digest inner;
  bool ok = Sha256::hash(buf.data(), Sha256::kBlockSize + msg_len, inner);

  // 4. outer = SHA256((K' ^ opad) || inner)
  for (size_t i = 0; i < Sha256::kBlockSize; i++) buf[i] = k0[i] ^ 0x5c;
  std::memcpy(buf.data() + Sha256::kBlockSize, inner.data(), inner.size());
  ok = ok && Sha256::hash(buf.data(), Sha256::kBlockSize + inner.size(), out);

  // The padded key and the buffer held key material: wipe them (a volatile
  // write, so the compiler cannot drop it as "never read again").
  volatile uint8_t* v = k0;
  for (size_t i = 0; i < sizeof k0; i++) v[i] = 0;
  v = buf.data();
  for (size_t i = 0; i < buf.size(); i++) v[i] = 0;
  return ok;
}

}  // namespace wr
