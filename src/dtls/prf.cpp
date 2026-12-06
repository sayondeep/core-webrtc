#include "dtls/prf.h"

#include <cstring>
#include <vector>

#include "crypto/hmac.h"

namespace wr::dtls {

// Clears memory that held key material. The volatile writes cannot be
// removed by the compiler as "stored but never read".
static void wipe(void* p, size_t n) {
  volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
  for (size_t i = 0; i < n; i++) v[i] = 0;
}

bool tls12_prf_sha256(const uint8_t* secret, size_t secret_len, const char* label, const uint8_t* seed,
                      size_t seed_len, uint8_t* out, size_t out_len) {
  constexpr size_t kHash = Sha256::kDigestSize;  // 32: one HMAC-SHA256 = one piece of output

  // seed' = label + seed
  const size_t label_len = std::strlen(label);
  // Labels are a few words, seeds two 32-byte randoms. A bound keeps
  // label_len + seed_len from ever wrapping (and at -O2 the compiler insists:
  // without it, it warns that the copy below could be 2 GB long).
  if (label_len > 256 || seed_len > 4096) return false;
  std::vector<uint8_t> seed2(label_len + seed_len);
  std::memcpy(seed2.data(), label, label_len);
  if (seed_len > 0) std::memcpy(seed2.data() + label_len, seed, seed_len);

  // One buffer for "A(i) + seed'", the input of each output piece.
  std::vector<uint8_t> a_and_seed(kHash + seed2.size());
  std::memcpy(a_and_seed.data() + kHash, seed2.data(), seed2.size());

  Sha256::Digest a;      // A(i)
  Sha256::Digest piece;  // HMAC(secret, A(i) + seed')
  bool ok = true;
  size_t done = 0;
  for (int i = 1; done < out_len; i++) {
    // A(i) = HMAC(secret, A(i-1)); A(0) = seed'
    if (i == 1)
      ok = ok && hmac_sha256(secret, secret_len, seed2.data(), seed2.size(), a);
    else
      ok = ok && hmac_sha256(secret, secret_len, a.data(), a.size(), a);
    // piece i = HMAC(secret, A(i) + seed')
    std::memcpy(a_and_seed.data(), a.data(), kHash);
    ok = ok && hmac_sha256(secret, secret_len, a_and_seed.data(), a_and_seed.size(), piece);
    // Take what is still needed: all 32 bytes, or the front of the last piece.
    size_t take = out_len - done < kHash ? out_len - done : kHash;
    std::memcpy(out + done, piece.data(), take);
    done += take;
  }

  // A(i) and the pieces are derived from the secret: do not leave them behind.
  wipe(a.data(), a.size());
  wipe(piece.data(), piece.size());
  wipe(a_and_seed.data(), kHash);
  if (!ok) wipe(out, out_len);
  return ok;
}

}  // namespace wr::dtls
