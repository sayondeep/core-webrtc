#include "dtls/srtp_keys.h"

#include <cstring>

#include "crypto/sha256.h"
#include "dtls/prf.h"

namespace wr::dtls {

// RFC 5764 §4.1.2 (and RFC 7714 §14.2 for the GCM ones): master key and
// master salt length per profile. The 80 / 32 in the names is the length of
// the authentication tag in bits, which does not change the keys.
static const SrtpProfile kProfiles[] = {
    {0x0001, "SRTP_AES128_CM_HMAC_SHA1_80", 16, 14},
    {0x0002, "SRTP_AES128_CM_HMAC_SHA1_32", 16, 14},
    {0x0007, "SRTP_AEAD_AES_128_GCM", 16, 12},
    {0x0008, "SRTP_AEAD_AES_256_GCM", 32, 12},
};

const SrtpProfile* find_srtp_profile(uint16_t id) {
  for (const SrtpProfile& p : kProfiles)
    if (p.id == id) return &p;
  return nullptr;
}

static void wipe_bytes(Bytes& b) {
  volatile uint8_t* v = b.data();
  for (size_t i = 0; i < b.size(); i++) v[i] = 0;
  b.clear();
}

void SrtpKeys::wipe() {
  wipe_bytes(client.key);
  wipe_bytes(client.salt);
  wipe_bytes(server.key);
  wipe_bytes(server.salt);
  profile = 0;
}

std::string SrtpKeys::check_value() const {
  if (empty()) return "";
  // One fixed buffer on the stack, wiped after use. (A growing vector would
  // leave freed copies of the first keys behind each time it moves.)
  uint8_t all[2 * (32 + 14)];  // the largest profile in kProfiles
  size_t n = 0;
  for (const Bytes* b : {&client.key, &server.key, &client.salt, &server.salt}) {
    if (n + b->size() > sizeof all) return "";
    std::memcpy(all + n, b->data(), b->size());
    n += b->size();
  }
  Sha256::Digest d;
  bool ok = Sha256::hash(all, n, d);
  volatile uint8_t* v = all;
  for (size_t i = 0; i < sizeof all; i++) v[i] = 0;
  return ok ? to_hex(d.data(), 4) : "";
}

bool export_srtp_keys(uint16_t profile, const uint8_t* master, size_t master_len, const uint8_t client_random[32],
                      const uint8_t server_random[32], SrtpKeys& out, std::string* error) {
  out.wipe();
  const SrtpProfile* p = find_srtp_profile(profile);
  if (!p) {
    if (error) *error = "unknown SRTP profile " + std::to_string(profile);
    return false;
  }

  // seed = client_random + server_random (this order; "key expansion" uses the other)
  uint8_t seed[64];
  std::memcpy(seed, client_random, 32);
  std::memcpy(seed + 32, server_random, 32);

  // 2 keys + 2 salts
  const size_t total = 2 * (p->key_len + p->salt_len);
  Bytes material(total);
  if (!tls12_prf_sha256(master, master_len, "EXTRACTOR-dtls_srtp", seed, sizeof seed, material.data(), total)) {
    if (error) *error = "the crypto library is not available";
    return false;
  }

  // Split: client key | server key | client salt | server salt  (RFC 5764 §4.2)
  const uint8_t* at = material.data();
  auto take = [&](Bytes& to, size_t n) {
    to.assign(at, at + n);
    at += n;
  };
  take(out.client.key, p->key_len);
  take(out.server.key, p->key_len);
  take(out.client.salt, p->salt_len);
  take(out.server.salt, p->salt_len);
  out.profile = profile;

  wipe_bytes(material);
  return true;
}

}  // namespace wr::dtls
