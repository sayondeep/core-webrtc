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
constexpr uint16_t kAttrUsername = 0x0006;          // Step 7
constexpr uint16_t kAttrMessageIntegrity = 0x0008;  // Step 7
constexpr uint16_t kAttrErrorCode = 0x0009;         // Step 7
constexpr uint16_t kAttrXorMappedAddress = 0x0020;
// Step 16 — the four attributes ICE adds to a Binding Request (RFC 8445 §16.1)
constexpr uint16_t kAttrPriority = 0x0024;        // u32: priority of the sender's candidate, were it prflx
constexpr uint16_t kAttrUseCandidate = 0x0025;    // empty: "I nominate this pair" (Step 17)
constexpr uint16_t kAttrIceControlled = 0x8029;   // u64 tie-breaker: "I am the controlled agent"
constexpr uint16_t kAttrIceControlling = 0x802A;  // u64 tie-breaker: "I am the controlling agent"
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

// How to finish a message when serializing.
struct Seal {
  const Bytes* integrity_key = nullptr;  // Step 7: append MESSAGE-INTEGRITY with this key
  bool fingerprint = false;              // Step 6: append FINGERPRINT (always last)
};

// A Binding Request (what stun_probe hand-built in Step 2).
Bytes build_binding_request(const TransactionId& txid, Seal seal = {});

// Step 4 — the reverse of parse(): header + TLV attributes with padding.
// Steps 6/7 — then MESSAGE-INTEGRITY and/or FINGERPRINT, in that order.
Bytes serialize(const Message& m, Seal seal = {});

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

// Step 7 — MESSAGE-INTEGRITY (RFC 8489 §14.5)
//
//   value = HMAC-SHA1(key, every byte of the message BEFORE this attribute)   (20 bytes)
//
// Same trick as FINGERPRINT, one level earlier: when the HMAC is computed, the
// header length must point to the END of MESSAGE-INTEGRITY (it counts the
// 24-byte MI attribute but NOT a FINGERPRINT that may follow).
// Order on the wire:  ...attributes... | MESSAGE-INTEGRITY | FINGERPRINT
//
// The key:
//   short-term credential (ICE): key = the password itself (the peer's ice-pwd)
//   long-term credential (TURN): key = MD5(username ":" realm ":" password)  (Step 32)
enum class Integrity { Absent, Valid, Invalid };

Integrity check_integrity(const uint8_t* data, size_t len, const Bytes& key);

// Step 4/7 — build attribute values.
Attribute make_xor_address(const Address& addr, const TransactionId& txid);
Attribute make_software(const std::string& name);
Attribute make_username(const std::string& username);
// ERROR-CODE: e.g. 401 "Unauthorized", 400 "Bad Request" (RFC 8489 §14.8)
Attribute make_error_code(int code, const std::string& reason);
std::optional<int> decode_error_code(const Attribute& a, std::string* reason = nullptr);

// Step 16 — ICE attributes. u32 / u64 values are big-endian like everything in STUN.
Attribute make_u32(uint16_t type, uint32_t v);  // PRIORITY
Attribute make_u64(uint16_t type, uint64_t v);  // ICE-CONTROLLED / ICE-CONTROLLING
std::optional<uint32_t> decode_u32(const Attribute& a);
std::optional<uint64_t> decode_u64(const Attribute& a);

// Error codes used by ICE.
constexpr int kErrBadRequest = 400;
constexpr int kErrUnauthorized = 401;
constexpr int kErrRoleConflict = 487;  // RFC 8445 §7.3.1.1

TransactionId random_txid();
const char* attr_name(uint16_t type);

}  // namespace wr::stun
