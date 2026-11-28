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

  Bytes b = stun::serialize(m, {nullptr, true});
  CHECK_EQ(b.size(), size_t(20 + 8 + 8));
  CHECK_EQ(int(b[2] << 8 | b[3]), 16);                      // length includes FINGERPRINT
  CHECK_EQ(int(b[b.size() - 8] << 8 | b[b.size() - 7]), 0x8028);  // last attribute
  CHECK(stun::check_fingerprint(b.data(), b.size()) == stun::Fingerprint::Valid);
}

TEST(fingerprint_detects_a_flipped_bit) {
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  Bytes b = stun::serialize(m, {nullptr, true});
  b[10] ^= 0x01;  // corrupt one bit of the transaction id
  CHECK(stun::check_fingerprint(b.data(), b.size()) == stun::Fingerprint::Invalid);
}

TEST(fingerprint_absent_when_not_requested) {
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  Bytes b = stun::serialize(m);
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

// ---- Step 7: MESSAGE-INTEGRITY ---------------------------------------------

static const char* kRfc5769Password = "VOkJxbRl1RmTxUk/WvJxBt";

TEST(integrity_rfc5769_sample_request) {
  // RFC 5769 §2.1: an ICE-style request with USERNAME "evtj:h6vY",
  // MESSAGE-INTEGRITY keyed with the password above, then FINGERPRINT.
  // (The sample pads with spaces 0x20 instead of zeros — padding content is ignored.)
  Bytes b = from_hex(
      "000100582112a442b7e7a701bc34d686fa87dfae"
      "802200105354554e207465737420636c69656e74"
      "002400046e0001ff"
      "80290008932ff9b151263b36"
      "000600096576746a3a68367659202020"
      "000800149aeaa70cbfd8cb56781ef2b5b2d3f249c1b571a2"
      "80280004e57a3bcf");
  Bytes key(kRfc5769Password, kRfc5769Password + 22);
  auto m = stun::parse(b.data(), b.size());
  CHECK(m.has_value());
  CHECK(stun::check_integrity(b.data(), b.size(), key) == stun::Integrity::Valid);
  CHECK(stun::check_fingerprint(b.data(), b.size()) == stun::Fingerprint::Valid);
}

TEST(integrity_rfc5769_sample_response) {
  Bytes b = from_hex(
      "0101003c2112a442b7e7a701bc34d686fa87dfae"
      "8022000b7465737420766563746f7220"
      "002000080001a147e112a643"
      "000800142b91f599fd9e90c38c7489f92af9ba53f06be7d7"
      "80280004c07d4c96");
  Bytes key(kRfc5769Password, kRfc5769Password + 22);
  CHECK(stun::check_integrity(b.data(), b.size(), key) == stun::Integrity::Valid);
}

TEST(integrity_wrong_password_is_invalid) {
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  m.attrs.push_back(stun::make_username("cam:phone"));
  Bytes right = from_hex("73656372657431");  // "secret1"
  Bytes wrong = from_hex("73656372657432");  // "secret2"
  Bytes b = stun::serialize(m, {&right, true});
  CHECK(stun::check_integrity(b.data(), b.size(), right) == stun::Integrity::Valid);
  CHECK(stun::check_integrity(b.data(), b.size(), wrong) == stun::Integrity::Invalid);
}

TEST(integrity_detects_tampering_but_fingerprint_can_be_recomputed) {
  // An attacker flips a bit and recomputes FINGERPRINT (anyone can do CRC32)...
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  m.attrs.push_back(stun::make_username("cam:phone"));
  Bytes key = from_hex("736563726574");  // "secret"
  Bytes b = stun::serialize(m, {&key, false});
  b[10] ^= 0x01;
  // ...but cannot fix MESSAGE-INTEGRITY without the key.
  CHECK(stun::check_integrity(b.data(), b.size(), key) == stun::Integrity::Invalid);
}

TEST(error_code_roundtrip) {
  auto a = stun::make_error_code(401, "Unauthorized");
  CHECK_EQ(to_hex(a.value.data(), 4), std::string("00000401"));
  std::string reason;
  int code = stun::decode_error_code(a, &reason).value_or(-1);
  CHECK_EQ(code, 401);
  CHECK_EQ(reason, std::string("Unauthorized"));
}

// ---- Step 8: untrusted input without exceptions -----------------------------

TEST(parse_rejects_attribute_that_lies_about_its_length) {
  // Header says body = 8 bytes; the attribute inside claims 500 bytes of value.
  Bytes b = from_hex("00010008" "2112a442" "000000000000000000000000" "802201f4" "41414141");
  CHECK(!stun::parse(b.data(), b.size()).has_value());
}

TEST(parse_rejects_truncated_header) {
  Bytes b = from_hex("00012112a442");  // 6 bytes: not even a header
  CHECK(!stun::parse(b.data(), b.size()).has_value());
}

TEST(byte_reader_error_is_sticky) {
  Bytes b = from_hex("0102");
  ByteReader r(b.data(), b.size());
  r.u32();               // too long -> error
  CHECK(!r.ok());
  CHECK_EQ(int(r.u8()), 0);  // even a 1-byte read now fails safely
  CHECK(!r.ok());
}

TEST(random_txids_differ) {
  CHECK(stun::random_txid() != stun::random_txid());
}
