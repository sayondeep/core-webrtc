// stun/message.h — STUN message parsing and building (RFC 8489).
//
// A STUN message = 20-byte header + a list of ATTRIBUTES.
// Every attribute is TLV (Type-Length-Value), padded to a 4-byte boundary:
//
//    0                   1                   2                   3
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |         Type                  |            Length             |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |                         Value (variable)                ....  |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
//   Length = bytes of Value only, WITHOUT the padding.
//   e.g. SOFTWARE "abc" -> length 3, then 1 zero byte of padding.
//
// Every STUN user in WebRTC — ICE checks, TURN allocations, our STUN server —
// is just this same message format with different types and attributes.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::stun {

constexpr uint32_t kMagicCookie = 0x2112A442;
constexpr size_t kHeaderSize = 20;

// Message types (RFC 8489 §18.2)
constexpr uint16_t kBindingRequest = 0x0001;
constexpr uint16_t kBindingSuccess = 0x0101;
constexpr uint16_t kBindingError = 0x0111;

// Attribute types (RFC 8489 §18.3). 0x0000–0x7FFF are "comprehension-required":
// a receiver that doesn't understand one must reject the message.
// 0x8000–0xFFFF are "comprehension-optional": safe to ignore.
constexpr uint16_t kAttrMappedAddress = 0x0001;     // old, un-XOR'd form
constexpr uint16_t kAttrXorMappedAddress = 0x0020;
constexpr uint16_t kAttrSoftware = 0x8022;
constexpr uint16_t kAttrFingerprint = 0x8028;

using TransactionId = std::array<uint8_t, 12>;

struct Attribute {
  uint16_t type;
  Bytes value;  // unpadded
};

struct Message {
  uint16_t type = 0;
  TransactionId txid{};
  std::vector<Attribute> attrs;

  const Attribute* find(uint16_t attr_type) const;
};

struct Address {
  int family = 0;    // 4 or 6
  std::string ip;
  uint16_t port = 0;
  std::string to_string() const;
};

// Returns nullopt if the bytes are not a well-formed STUN message.
std::optional<Message> parse(const uint8_t* data, size_t len);

// Decode XOR-MAPPED-ADDRESS (needs the txid for IPv6) and plain MAPPED-ADDRESS.
std::optional<Address> decode_xor_address(const Attribute& a, const TransactionId& txid);
std::optional<Address> decode_plain_address(const Attribute& a);

// A Binding Request (what stun_probe hand-built in Step 2), optionally with FINGERPRINT.
Bytes build_binding_request(const TransactionId& txid, bool with_fingerprint = false);

// Step 4 — the reverse of parse(): header + TLV attributes with padding.
// Step 6 — with_fingerprint appends FINGERPRINT as the very last attribute.
Bytes serialize(const Message& m, bool with_fingerprint = false);

// Step 6 — FINGERPRINT (RFC 8489 §14.7)
//
//   value = CRC32(every byte of the message BEFORE this attribute) XOR 0x5354554E
//
// Two subtle rules:
//   1. FINGERPRINT must be the LAST attribute.
//   2. The header's length field must ALREADY include the 8-byte FINGERPRINT
//      attribute when the CRC is computed — so the length is patched first,
//      then the CRC is taken over the header + preceding attributes.
constexpr uint32_t kFingerprintXor = 0x5354554E;  // "STUN" in ASCII

enum class Fingerprint { Absent, Valid, Invalid };

// Check the FINGERPRINT of a raw received datagram (already accepted by parse()).
Fingerprint check_fingerprint(const uint8_t* data, size_t len);

// Step 4 — build attribute values.
Attribute make_xor_address(const Address& addr, const TransactionId& txid);
Attribute make_software(const std::string& name);

TransactionId random_txid();
const char* attr_name(uint16_t type);

}  // namespace wr::stun
