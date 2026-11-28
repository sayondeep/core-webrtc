// Unit tests for STUN + CRC32. Run: ./build/tests

#include <string>

#include "core/bytes.h"
#include "crypto/crc32.h"
#include "stun/message.h"
#include "test.h"

using namespace wr;

TEST(crc32_standard_check_value) {
  // "123456789" -> 0xCBF43926 is the published check value for this CRC-32.
  std::string s = "123456789";
  CHECK_EQ(crc32(reinterpret_cast<const uint8_t*>(s.data()), s.size()), 0xCBF43926u);
  CHECK_EQ(crc32(nullptr, 0), 0u);
}

TEST(fingerprint_is_last_and_length_counts_it) {
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  m.attrs.push_back(stun::make_software("abc"));  // 4-byte header + 3 + 1 pad = 8

  Bytes b = stun::serialize(m, true);
  CHECK_EQ(b.size(), size_t(20 + 8 + 8));
  CHECK_EQ(int(b[2] << 8 | b[3]), 16);                      // length includes FINGERPRINT
  CHECK_EQ(int(b[b.size() - 8] << 8 | b[b.size() - 7]), 0x8028);  // last attribute
  CHECK(stun::check_fingerprint(b.data(), b.size()) == stun::Fingerprint::Valid);
}

TEST(fingerprint_detects_a_flipped_bit) {
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  Bytes b = stun::serialize(m, true);
  b[10] ^= 0x01;  // corrupt one bit of the transaction id
  CHECK(stun::check_fingerprint(b.data(), b.size()) == stun::Fingerprint::Invalid);
}

TEST(fingerprint_absent_when_not_requested) {
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  Bytes b = stun::serialize(m, false);
  CHECK(stun::check_fingerprint(b.data(), b.size()) == stun::Fingerprint::Absent);
}

TEST(fingerprint_rfc5769_sample_ipv4_response) {
  // RFC 5769 §2.2: a real Binding Success Response. Its MESSAGE-INTEGRITY needs
  // Step 7, but its FINGERPRINT (last 8 bytes) we can already verify.
  Bytes b = from_hex(
      "0101003c2112a442b7e7a701bc34d686fa87dfae"
      "8022000b7465737420766563746f7220"
      "002000080001a147e112a643"
      "000800142b91f599fd9e90c38c7489f92af9ba53f06be7d7"
      "80280004c07d4c96");
  CHECK(stun::parse(b.data(), b.size()).has_value());
  CHECK(stun::check_fingerprint(b.data(), b.size()) == stun::Fingerprint::Valid);
}
