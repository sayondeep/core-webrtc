// SHA-1 and HMAC-SHA1 against the official test vectors.
// A pass means we compute exactly the same bytes as Chrome and every other stack.

#include <string>

#include "core/bytes.h"
#include "crypto/hmac.h"
#include "crypto/sha1.h"
#include "crypto/sha256.h"
#include "test.h"

using namespace wr;

static std::string sha1_hex(const std::string& s) {
  return to_hex(Sha1::hash(reinterpret_cast<const uint8_t*>(s.data()), s.size()).data(), 20);
}

static std::string hmac_hex(const Bytes& key, const std::string& msg) {
  auto mac = hmac_sha1(key.data(), key.size(), reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
  return to_hex(mac.data(), mac.size());
}

static Bytes str_bytes(const std::string& s) { return Bytes(s.begin(), s.end()); }

// ---- SHA-1: RFC 3174 §7.3 / FIPS 180 examples ------------------------------

TEST(sha1_empty) { CHECK_EQ(sha1_hex(""), "da39a3ee5e6b4b0d3255bfef95601890afd80709"); }

TEST(sha1_abc) { CHECK_EQ(sha1_hex("abc"), "a9993e364706816aba3e25717850c26c9cd0d89d"); }

TEST(sha1_two_blocks) {
  // 56 bytes: the padding no longer fits in one block, forcing a second.
  CHECK_EQ(sha1_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
           "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
}

TEST(sha1_million_a_fed_in_odd_pieces) {
  Sha1 s;
  std::string chunk(997, 'a');  // 997 doesn't divide 64: exercises update() buffering
  size_t left = 1000000;
  while (left > 0) {
    size_t n = left < chunk.size() ? left : chunk.size();
    s.update(reinterpret_cast<const uint8_t*>(chunk.data()), n);
    left -= n;
  }
  auto d = s.finish();
  CHECK_EQ(to_hex(d.data(), d.size()), "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
}

// ---- HMAC-SHA1: RFC 2202 §3 ------------------------------------------------

TEST(hmac_sha1_rfc2202_case1) {
  CHECK_EQ(hmac_hex(Bytes(20, 0x0b), "Hi There"), "b617318655057264e28bc0b6fb378c8ef146be00");
}

TEST(hmac_sha1_rfc2202_case2) {
  CHECK_EQ(hmac_hex(str_bytes("Jefe"), "what do ya want for nothing?"),
           "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");
}

TEST(hmac_sha1_rfc2202_case6_long_key) {
  // 80-byte key > 64-byte block: exercises "hash the key first".
  CHECK_EQ(hmac_hex(Bytes(80, 0xaa), "Test Using Larger Than Block-Size Key - Hash Key First"),
           "aa4ae5e15272d00e95705637ce8a3b55ed402112");
}

// ---- SHA-256 (Step 19, from Mbed TLS): the FIPS 180-4 example messages ---------------------

static std::string sha256_hex(const std::string& s) {
  Sha256::Digest d;
  if (!Sha256::hash(reinterpret_cast<const uint8_t*>(s.data()), s.size(), d)) return "failed";
  return to_hex(d.data(), d.size());
}

TEST(sha256_fips_vectors) {
  CHECK_EQ(sha256_hex(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  CHECK_EQ(sha256_hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  CHECK_EQ(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
           std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
  // The empty message through a null pointer must work too.
  Sha256::Digest d;
  CHECK(Sha256::hash(nullptr, 0, d));
  CHECK_EQ(to_hex(d.data(), 4), std::string("e3b0c442"));
}
