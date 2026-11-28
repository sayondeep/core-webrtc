#include "stun/message.h"

#include <arpa/inet.h>

#include <cstring>
#include <random>

#include "crypto/crc32.h"

namespace wr::stun {

const Attribute* Message::find(uint16_t attr_type) const {
  for (auto& a : attrs)
    if (a.type == attr_type) return &a;
  return nullptr;
}

std::string Address::to_string() const {
  return family == 6 ? "[" + ip + "]:" + std::to_string(port) : ip + ":" + std::to_string(port);
}

// ---------------------------------------------------------------------------
// parse — RFC 8489 §5 + §14
// ---------------------------------------------------------------------------
std::optional<Message> parse(const uint8_t* data, size_t len) {
  try {
    ByteReader r(data, len);
    Message m;

    // --- Header ------------------------------------------------------------
    m.type = r.u16();
    if (m.type & 0xC000) return std::nullopt;  // top 2 bits must be 00 (not RTP/DTLS)

    uint16_t body_len = r.u16();
    if (body_len % 4 != 0) return std::nullopt;            // always 4-byte aligned
    if (body_len != len - kHeaderSize) return std::nullopt;  // must match the datagram

    if (r.u32() != kMagicCookie) return std::nullopt;
    std::memcpy(m.txid.data(), r.ptr(12), 12);

    // --- Attributes: repeat TLV until the body is used up ------------------
    while (!r.empty()) {
      Attribute a;
      a.type = r.u16();
      uint16_t vlen = r.u16();
      const uint8_t* v = r.ptr(vlen);  // throws if length lies about the data
      a.value.assign(v, v + vlen);
      r.skip((4 - vlen % 4) % 4);      // skip padding to the next 4-byte boundary
      m.attrs.push_back(std::move(a));
    }
    return m;
  } catch (const std::out_of_range&) {
    return std::nullopt;  // truncated / malicious packet
  }
}

// ---------------------------------------------------------------------------
// Address attributes — RFC 8489 §14.1 (MAPPED) and §14.2 (XOR-MAPPED)
//
//    0                   1                   2                   3
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |0 0 0 0 0 0 0 0|    Family     |         X-Port                |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |                X-Address (32 bits or 128 bits)                |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
// WHY XOR? Some old NAT routers "helpfully" scanned packet payloads for their
// own public IP and rewrote it — corrupting STUN replies. XOR-ing the address
// with the magic cookie hides it from those routers. It's obfuscation, not
// security.
//
//   port : X-Port XOR (top 16 bits of the cookie = 0x2112)
//   IPv4 : X-Address XOR 0x2112A442
//   IPv6 : X-Address XOR (cookie || transaction id)   — 4 + 12 = 16 bytes
// ---------------------------------------------------------------------------

static std::optional<Address> decode_address(const Attribute& a, bool xored, const TransactionId* txid) {
  try {
    ByteReader r(a.value.data(), a.value.size());
    r.u8();  // reserved
    uint8_t family = r.u8();
    uint16_t port = r.u16();
    if (xored) port ^= uint16_t(kMagicCookie >> 16);

    Address out;
    out.port = port;
    char buf[INET6_ADDRSTRLEN];

    if (family == 0x01) {  // IPv4
      uint32_t ip = r.u32();
      if (xored) ip ^= kMagicCookie;
      in_addr in{};
      in.s_addr = htonl(ip);
      inet_ntop(AF_INET, &in, buf, sizeof buf);
      out.family = 4;
    } else if (family == 0x02) {  // IPv6
      uint8_t ip[16];
      std::memcpy(ip, r.ptr(16), 16);
      if (xored) {
        uint8_t mask[16] = {0x21, 0x12, 0xA4, 0x42};
        std::memcpy(mask + 4, txid->data(), 12);
        for (int i = 0; i < 16; i++) ip[i] ^= mask[i];
      }
      inet_ntop(AF_INET6, ip, buf, sizeof buf);
      out.family = 6;
    } else {
      return std::nullopt;
    }
    out.ip = buf;
    return out;
  } catch (const std::out_of_range&) {
    return std::nullopt;
  }
}

std::optional<Address> decode_xor_address(const Attribute& a, const TransactionId& txid) {
  return decode_address(a, true, &txid);
}

std::optional<Address> decode_plain_address(const Attribute& a) {
  return decode_address(a, false, nullptr);
}

// ---------------------------------------------------------------------------

Bytes build_binding_request(const TransactionId& txid, bool with_fingerprint) {
  Message m;
  m.type = kBindingRequest;
  m.txid = txid;
  return serialize(m, with_fingerprint);
}

// ---------------------------------------------------------------------------
// serialize — Step 4. Mirror image of parse().
// ---------------------------------------------------------------------------
Bytes serialize(const Message& m, bool with_fingerprint) {
  ByteWriter w;
  w.u16(m.type);
  w.u16(0);  // length placeholder — we don't know it until attributes are written
  w.u32(kMagicCookie);
  w.bytes(m.txid.data(), m.txid.size());

  for (auto& a : m.attrs) {
    w.u16(a.type);
    w.u16(uint16_t(a.value.size()));  // UNPADDED length
    w.bytes(a.value.data(), a.value.size());
    for (size_t i = a.value.size(); i % 4 != 0; i++) w.u8(0);  // pad to 4 bytes
  }

  // Back-patch the length: everything after the 20-byte header.
  w.put_u16_at(2, uint16_t(w.size() - kHeaderSize));

  if (with_fingerprint) {
    // Rule 2: the length must already count the FINGERPRINT attribute
    // (4-byte TLV header + 4-byte value = 8) BEFORE we compute the CRC.
    w.put_u16_at(2, uint16_t(w.size() - kHeaderSize + 8));
    uint32_t crc = crc32(w.data(), w.size()) ^ kFingerprintXor;
    w.u16(kAttrFingerprint);
    w.u16(4);
    w.u32(crc);  // Rule 1: nothing may follow this
  }
  return w.buffer();
}

Fingerprint check_fingerprint(const uint8_t* data, size_t len) {
  // FINGERPRINT, if present, is the last 8 bytes: type(2) len(2) value(4).
  if (len < kHeaderSize + 8) return Fingerprint::Absent;
  const uint8_t* attr = data + len - 8;
  uint16_t type = uint16_t(attr[0] << 8 | attr[1]);
  uint16_t alen = uint16_t(attr[2] << 8 | attr[3]);
  if (type != kAttrFingerprint || alen != 4) return Fingerprint::Absent;

  uint32_t got = uint32_t(attr[4]) << 24 | uint32_t(attr[5]) << 16 | uint32_t(attr[6]) << 8 | attr[7];
  // The received header length already includes the FINGERPRINT attribute,
  // which is exactly the state the sender computed its CRC in.
  uint32_t want = crc32(data, len - 8) ^ kFingerprintXor;
  return got == want ? Fingerprint::Valid : Fingerprint::Invalid;
}

// The encoder for XOR-MAPPED-ADDRESS — same XOR as decode_address(), applied
// in the other direction (XOR is its own inverse: (x ^ k) ^ k == x).
Attribute make_xor_address(const Address& addr, const TransactionId& txid) {
  ByteWriter w;
  w.u8(0);  // reserved
  w.u8(addr.family == 6 ? 0x02 : 0x01);
  w.u16(uint16_t(addr.port ^ (kMagicCookie >> 16)));

  if (addr.family == 6) {
    uint8_t ip[16];
    inet_pton(AF_INET6, addr.ip.c_str(), ip);
    uint8_t mask[16] = {0x21, 0x12, 0xA4, 0x42};
    std::memcpy(mask + 4, txid.data(), 12);
    for (int i = 0; i < 16; i++) w.u8(ip[i] ^ mask[i]);
  } else {
    in_addr in{};
    inet_pton(AF_INET, addr.ip.c_str(), &in);
    w.u32(ntohl(in.s_addr) ^ kMagicCookie);
  }
  return Attribute{kAttrXorMappedAddress, w.buffer()};
}

Attribute make_software(const std::string& name) {
  return Attribute{kAttrSoftware, Bytes(name.begin(), name.end())};
}

TransactionId random_txid() {
  static std::random_device rng;
  TransactionId t;
  for (auto& b : t) b = uint8_t(rng());
  return t;
}

const char* attr_name(uint16_t type) {
  switch (type) {
    case kAttrMappedAddress: return "MAPPED-ADDRESS";
    case kAttrXorMappedAddress: return "XOR-MAPPED-ADDRESS";
    case kAttrSoftware: return "SOFTWARE";
    case kAttrFingerprint: return "FINGERPRINT";
    case 0x0006: return "USERNAME";
    case 0x0008: return "MESSAGE-INTEGRITY";
    case 0x0009: return "ERROR-CODE";
    case 0x802B: return "RESPONSE-ORIGIN";
    case 0x802C: return "OTHER-ADDRESS";
    default: return "unknown";
  }
}

}  // namespace wr::stun
