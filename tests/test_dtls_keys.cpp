// Step 21 — the TLS 1.2 PRF (by hand) and the SRTP key export (RFC 5764 §4.2).
//
// Three independent references:
//   - a published PRF test vector (P_SHA256, "test label")
//   - Mbed TLS's own PRF (mbedtls_ssl_tls_prf), the one its handshake uses
//   - values computed with Python's hmac module, which shares no code with us
// The handshake tests (both ends get the same keys) are in test_dtls.cpp.

#include <cstring>
#include <string>

#include "core/bytes.h"
#include "crypto/psa_init.h"
#include "dtls/prf.h"
#include "dtls/srtp_keys.h"
#include "mbedtls/ssl.h"
#include "test.h"

using namespace wr;
using namespace wr::dtls;

static Bytes prf(const Bytes& secret, const char* label, const Bytes& seed, size_t n) {
  Bytes out(n);
  if (!tls12_prf_sha256(secret.data(), secret.size(), label, seed.data(), seed.size(), out.data(), n)) return {};
  return out;
}

static Bytes hex(const std::string& h) {
  Bytes b;
  for (size_t i = 0; i + 1 < h.size(); i += 2) b.push_back(uint8_t(std::stoi(h.substr(i, 2), nullptr, 16)));
  return b;
}

// ---- the PRF ---------------------------------------------------------------------------------

TEST(prf_sha256_published_test_vector) {
  // The TLS 1.2 PRF vector for P_SHA256 circulated on the IETF TLS list (and
  // used by many TLS libraries' tests): 100 bytes = 4 pieces, the last cut to 4 bytes.
  Bytes out = prf(hex("9bbe436ba940f017b17652849a71db35"), "test label", hex("a0ba9f936cda311827a6f796ffd5198c"), 100);
  CHECK_EQ(to_hex(out.data(), out.size()),
           std::string("e3f229ba727be17b8d122620557cd453c2aab21d07c3d495329b52d4e61edb5a6b301791e90d35c9c9a46b4e14baf9af"
                       "0fa022f7077def17abfd3797c0564bab4fbc91666e9def9b97fce34f796789baa48082d122ee42c5a72e5a5110fff70"
                       "187347b66"));
}

TEST(prf_same_as_mbedtls_for_all_lengths) {
  // Mbed TLS makes the master secret and its record keys with its own PRF.
  // Ours must give the same bytes: secrets shorter and longer than the HMAC
  // block, outputs that end inside a piece, on a piece boundary, and long ones.
  CHECK(crypto_init());
  int compared = 0;
  for (size_t secret_len : {1, 32, 48, 64, 65, 100}) {
    for (size_t out_len : {1, 12, 31, 32, 33, 48, 60, 64, 100, 1000}) {
      for (const char* label : {"EXTRACTOR-dtls_srtp", "key expansion", "x"}) {
        Bytes secret(secret_len), seed(64);
        for (size_t i = 0; i < secret_len; i++) secret[i] = uint8_t(i * 31 + out_len);
        for (size_t i = 0; i < seed.size(); i++) seed[i] = uint8_t(i * 17 + secret_len);
        Bytes want(out_len);
        CHECK_EQ(mbedtls_ssl_tls_prf(MBEDTLS_SSL_TLS_PRF_SHA256, secret.data(), secret.size(), label, seed.data(),
                                     seed.size(), want.data(), want.size()),
                 0);
        Bytes got = prf(secret, label, seed, out_len);
        CHECK(got == want);
        compared++;
      }
    }
  }
  CHECK_EQ(compared, 180);
}

TEST(prf_a_longer_output_starts_with_the_shorter_one) {
  // The pieces do not depend on how many are asked for: 60 bytes are the 64
  // of two pieces with the last 4 cut off.
  Bytes secret(48, 0x42), seed(64, 0x07);
  Bytes p48 = prf(secret, "EXTRACTOR-dtls_srtp", seed, 48);
  Bytes p60 = prf(secret, "EXTRACTOR-dtls_srtp", seed, 60);
  Bytes p64 = prf(secret, "EXTRACTOR-dtls_srtp", seed, 64);
  CHECK(Bytes(p60.begin(), p60.begin() + 48) == p48);
  CHECK(Bytes(p64.begin(), p64.begin() + 60) == p60);
}

TEST(prf_one_changed_bit_changes_every_byte) {
  Bytes secret(48, 0x42), seed(64, 0x07);
  Bytes a = prf(secret, "EXTRACTOR-dtls_srtp", seed, 60);
  auto same_bytes = [&](const Bytes& b) {
    int n = 0;
    for (size_t i = 0; i < a.size(); i++) n += a[i] == b[i];
    return n;  // random bytes agree by chance about once in 256
  };
  Bytes s2 = secret;
  s2[47] ^= 1;  // the secret
  CHECK(same_bytes(prf(s2, "EXTRACTOR-dtls_srtp", seed, 60)) < 6);
  Bytes seed2 = seed;
  seed2[0] ^= 0x80;  // the seed (a random)
  CHECK(same_bytes(prf(secret, "EXTRACTOR-dtls_srtp", seed2, 60)) < 6);
  CHECK(same_bytes(prf(secret, "EXTRACTOR-dtls_srtP", seed, 60)) < 6);  // the label: one letter
}

// ---- the SRTP key export -----------------------------------------------------------------------

TEST(srtp_export_known_values) {
  // Master secret 00 01 .. 2f, client random 32 x c1, server random 32 x 5e.
  // Expected values from Python (hmac + hashlib), shown step by step in the
  // Step 21 log entry of webrtc.md.
  Bytes master(48);
  for (size_t i = 0; i < 48; i++) master[i] = uint8_t(i);
  uint8_t cr[32], sr[32];
  std::memset(cr, 0xc1, 32);
  std::memset(sr, 0x5e, 32);
  SrtpKeys k;
  std::string why;
  CHECK(export_srtp_keys(0x0001, master.data(), master.size(), cr, sr, k, &why));
  CHECK_EQ(int(k.profile), 1);
  CHECK_EQ(to_hex(k.client.key.data(), k.client.key.size()), std::string("38abefce71aad5286cd827071122583f"));
  CHECK_EQ(to_hex(k.server.key.data(), k.server.key.size()), std::string("909b6d96f761d9ec4d2b8e49f9595fa8"));
  CHECK_EQ(to_hex(k.client.salt.data(), k.client.salt.size()), std::string("965d93ee1ae7bf623b8d7414f6d6"));
  CHECK_EQ(to_hex(k.server.salt.data(), k.server.salt.size()), std::string("5766a612353da936d8065dfbb54d"));
}

TEST(srtp_export_splits_key_key_salt_salt) {
  // RFC 5764 §4.2: client key | server key | client salt | server salt,
  // for each profile with its own sizes.
  Bytes master(48, 0x33);
  uint8_t cr[32], sr[32];
  for (int i = 0; i < 32; i++) cr[i] = uint8_t(i), sr[i] = uint8_t(100 + i);
  Bytes seed(cr, cr + 32);
  seed.insert(seed.end(), sr, sr + 32);  // client_random first

  struct Case {
    uint16_t profile;
    size_t key, salt;
  };
  for (Case c : {Case{0x0001, 16, 14}, Case{0x0002, 16, 14}, Case{0x0007, 16, 12}, Case{0x0008, 32, 12}}) {
    SrtpKeys k;
    CHECK(export_srtp_keys(c.profile, master.data(), master.size(), cr, sr, k));
    Bytes all = prf(master, "EXTRACTOR-dtls_srtp", seed, 2 * (c.key + c.salt));
    auto part = [&](size_t at, size_t n) { return Bytes(all.begin() + long(at), all.begin() + long(at + n)); };
    CHECK(k.client.key == part(0, c.key));
    CHECK(k.server.key == part(c.key, c.key));
    CHECK(k.client.salt == part(2 * c.key, c.salt));
    CHECK(k.server.salt == part(2 * c.key + c.salt, c.salt));
    const SrtpProfile* p = find_srtp_profile(c.profile);
    CHECK(p && p->key_len == c.key && p->salt_len == c.salt);
  }
}

TEST(srtp_export_the_order_of_the_randoms_matters) {
  // Swapped randoms (the "key expansion" order) give other keys: an end that
  // got the order wrong would decrypt nothing.
  Bytes master(48, 0x33);
  uint8_t cr[32], sr[32];
  std::memset(cr, 1, 32);
  std::memset(sr, 2, 32);
  SrtpKeys a, b;
  CHECK(export_srtp_keys(1, master.data(), 48, cr, sr, a));
  CHECK(export_srtp_keys(1, master.data(), 48, sr, cr, b));
  CHECK(a.client.key != b.client.key);
  CHECK(a.client.key != a.server.key);  // and the two directions differ
}

TEST(srtp_export_refuses_an_unknown_profile) {
  Bytes master(48, 0x33);
  uint8_t r[32] = {};
  SrtpKeys k;
  CHECK(export_srtp_keys(1, master.data(), 48, r, r, k));
  std::string why;
  CHECK(!export_srtp_keys(0x0003, master.data(), 48, r, r, k, &why));  // 0x0003-0x0004: unassigned
  CHECK(k.empty() && k.client.key.empty());                          // the old keys are gone too
  CHECK(why.find("unknown SRTP profile") != std::string::npos);
  CHECK(find_srtp_profile(0) == nullptr);
}

TEST(srtp_keys_check_value_and_wipe) {
  Bytes master(48, 0x33);
  uint8_t cr[32] = {}, sr[32] = {};
  SrtpKeys a, b;
  CHECK(export_srtp_keys(1, master.data(), 48, cr, sr, a));
  CHECK(export_srtp_keys(1, master.data(), 48, cr, sr, b));
  CHECK_EQ(a.check_value().size(), size_t(8));  // 4 bytes in hex
  CHECK_EQ(a.check_value(), b.check_value());
  b.server.salt[13] ^= 1;
  CHECK(a.check_value() != b.check_value());
  a.wipe();
  CHECK(a.empty() && a.client.key.empty() && a.server.salt.empty());
  CHECK_EQ(a.check_value(), std::string(""));
}
