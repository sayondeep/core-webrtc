// SHA-1 and HMAC-SHA1 against the official test vectors.
// A pass means we compute exactly the same bytes as Chrome and every other stack.

#include <string>

#include "core/bytes.h"
#include "crypto/hmac.h"
#include "crypto/psa_init.h"
#include "crypto/sha1.h"
#include "crypto/sha256.h"
#include "psa/crypto.h"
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

// ---- HMAC-SHA256 (Step 21, by hand on top of the library's SHA-256): RFC 4231 §4 --------

static std::string hmac256_hex(const Bytes& key, const Bytes& msg) {
  Sha256::Digest d;
  if (!hmac_sha256(key.data(), key.size(), msg.data(), msg.size(), d)) return "failed";
  return to_hex(d.data(), d.size());
}

TEST(hmac_sha256_rfc4231) {
  CHECK_EQ(hmac256_hex(Bytes(20, 0x0b), str_bytes("Hi There")),
           std::string("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));  // case 1
  CHECK_EQ(hmac256_hex(str_bytes("Jefe"), str_bytes("what do ya want for nothing?")),
           std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));  // case 2: key shorter than the tag
  CHECK_EQ(hmac256_hex(Bytes(20, 0xaa), Bytes(50, 0xdd)),
           std::string("773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe"));  // case 3
  // case 6: a 131-byte key is longer than the 64-byte block -> hashed first
  CHECK_EQ(hmac256_hex(Bytes(131, 0xaa), str_bytes("Test Using Larger Than Block-Size Key - Hash Key First")),
           std::string("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
  // case 7: long key and a message longer than one block
  CHECK_EQ(hmac256_hex(Bytes(131, 0xaa),
                       str_bytes("This is a test using a larger than block-size key and a larger than block-size data. "
                                 "The key needs to be hashed before being used by the HMAC algorithm.")),
           std::string("9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2"));
}

// The library has its own HMAC (PSA). Ours must give the same tag for every key
// length around the block size (63, 64, 65: padded, exact, hashed first) and
// for messages from empty to several blocks.
TEST(hmac_sha256_same_as_the_library_for_all_lengths) {
  CHECK(crypto_init());  // psa_import_key needs the library started
  int compared = 0;
  for (size_t key_len : {1, 16, 32, 48, 63, 64, 65, 100, 200}) {
    for (size_t msg_len : {0, 1, 55, 56, 63, 64, 65, 83, 115, 128, 300}) {
      Bytes key(key_len), msg(msg_len);
      for (size_t i = 0; i < key_len; i++) key[i] = uint8_t(i * 7 + key_len);
      for (size_t i = 0; i < msg_len; i++) msg[i] = uint8_t(i * 13 + msg_len);

      psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
      psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
      psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
      psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
      psa_key_id_t id = 0;
      CHECK(psa_import_key(&attr, key.data(), key.size(), &id) == PSA_SUCCESS);
      uint8_t want[32];
      size_t n = 0;
      CHECK(psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), msg.data(), msg.size(), want, sizeof want, &n) ==
            PSA_SUCCESS);
      psa_destroy_key(id);

      CHECK_EQ(hmac256_hex(key, msg), to_hex(want, n));
      compared++;
    }
  }
  CHECK_EQ(compared, 99);
}

