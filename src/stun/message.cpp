#include "stun/message.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>  // Step 9: lwIP declares AF_INET / inet_ntop here, not in arpa/inet.h

#include <cstring>

#include "crypto/crc32.h"
#include "crypto/hmac.h"
#include "platform/platform.h"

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
  if (len < kHeaderSize) return std::nullopt;
  ByteReader r(data, len);
  Message m;

  // --- Header --------------------------------------------------------------
  m.type = r.u16();
  if (m.type & 0xC000) return std::nullopt;  // top 2 bits must be 00 (not RTP/DTLS)

  uint16_t body_len = r.u16();
  if (body_len % 4 != 0) return std::nullopt;              // always 4-byte aligned
  if (body_len != len - kHeaderSize) return std::nullopt;  // must match the datagram

  if (r.u32() != kMagicCookie) return std::nullopt;
  std::memcpy(m.txid.data(), r.ptr(12), 12);  // safe: len >= 20 checked above

  // --- Attributes: repeat TLV until the body is used up --------------------
  while (!r.empty()) {
    Attribute a;
    a.type = r.u16();
    uint16_t vlen = r.u16();
    const uint8_t* v = r.ptr(vlen);  // nullptr if the length lies about the data
    r.skip((4 - vlen % 4) % 4);      // skip padding to the next 4-byte boundary
    if (!r.ok()) return std::nullopt;  // truncated / malicious packet
    a.value.assign(v, v + vlen);
    m.attrs.push_back(std::move(a));
  }
  return m;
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
    if (!r.ok()) return std::nullopt;
    if (xored) ip ^= kMagicCookie;
    in_addr in{};
    in.s_addr = htonl(ip);
    inet_ntop(AF_INET, &in, buf, sizeof buf);
    out.family = 4;
  } else if (family == 0x02) {  // IPv6
    const uint8_t* p = r.ptr(16);
    if (!r.ok()) return std::nullopt;
    uint8_t ip[16];
    std::memcpy(ip, p, 16);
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
}

std::optional<Address> decode_xor_address(const Attribute& a, const TransactionId& txid) {
  return decode_address(a, true, &txid);
}

std::optional<Address> decode_plain_address(const Attribute& a) {
  return decode_address(a, false, nullptr);
}

// ---------------------------------------------------------------------------

Bytes build_binding_request(const TransactionId& txid, Seal seal) {
  Message m;
  m.type = kBindingRequest;
  m.txid = txid;
  return serialize(m, seal);
}

// ---------------------------------------------------------------------------
// serialize — Step 4. Mirror image of parse().
// ---------------------------------------------------------------------------
Bytes serialize(const Message& m, Seal seal) {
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

  if (seal.integrity_key) {
    // Step 7: same trick as FINGERPRINT — the length must already count the
    // 24-byte MESSAGE-INTEGRITY attribute (4 header + 20 HMAC) before hashing.
    // (A FINGERPRINT added afterwards is NOT counted at this point.)
    w.put_u16_at(2, uint16_t(w.size() - kHeaderSize + 24));
    const Bytes& key = *seal.integrity_key;
    Sha1::Digest mac = hmac_sha1(key.data(), key.size(), w.data(), w.size());
    w.u16(kAttrMessageIntegrity);
    w.u16(20);
    w.bytes(mac.data(), mac.size());
  }

  if (seal.fingerprint) {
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

// ---------------------------------------------------------------------------
// check_integrity — Step 7
// ---------------------------------------------------------------------------
Integrity check_integrity(const uint8_t* data, size_t len, const Bytes& key) {
  // Walk the attributes to find where MESSAGE-INTEGRITY starts.
  size_t off = kHeaderSize;
  while (off + 4 <= len) {
    uint16_t type = uint16_t(data[off] << 8 | data[off + 1]);
    uint16_t alen = uint16_t(data[off + 2] << 8 | data[off + 3]);
    if (off + 4 + alen > len) return Integrity::Invalid;  // lying length

    if (type == kAttrMessageIntegrity) {
      if (alen != 20) return Integrity::Invalid;
      // Recreate exactly what the sender hashed: the bytes before MI, with the
      // header length pointing at the END of MI (ignoring a trailing FINGERPRINT).
      Bytes signed_part(data, data + off);
      uint16_t len_at_mi = uint16_t(off + 24 - kHeaderSize);
      signed_part[2] = uint8_t(len_at_mi >> 8);
      signed_part[3] = uint8_t(len_at_mi);

      Sha1::Digest want = hmac_sha1(key.data(), key.size(), signed_part.data(), signed_part.size());

      // Constant-time compare: don't leak HOW MANY bytes matched through timing.
      uint8_t diff = 0;
      for (int i = 0; i < 20; i++) diff |= uint8_t(want[i] ^ data[off + 4 + i]);
      return diff == 0 ? Integrity::Valid : Integrity::Invalid;
    }
    off += 4 + alen + (4 - alen % 4) % 4;
  }
  return Integrity::Absent;
}

Attribute make_username(const std::string& username) {
  return Attribute{kAttrUsername, Bytes(username.begin(), username.end())};
}

// ERROR-CODE (RFC 8489 §14.8):
//   | 0 (21 bits)  | Class (3 bits) | Number (8 bits) | Reason phrase (UTF-8) ...
//   code 401 -> class 4, number 1
Attribute make_error_code(int code, const std::string& reason) {
  ByteWriter w;
  w.u16(0);
  w.u8(uint8_t(code / 100));
  w.u8(uint8_t(code % 100));
  w.bytes(reinterpret_cast<const uint8_t*>(reason.data()), reason.size());
  return Attribute{kAttrErrorCode, w.buffer()};
}

std::optional<int> decode_error_code(const Attribute& a, std::string* reason) {
  if (a.value.size() < 4) return std::nullopt;
  int code = (a.value[2] & 0x07) * 100 + a.value[3];
  if (reason) reason->assign(a.value.begin() + 4, a.value.end());
  return code;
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

Attribute make_u32(uint16_t type, uint32_t v) {
  return Attribute{type, Bytes{uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)}};
}

Attribute make_u64(uint16_t type, uint64_t v) {
  Bytes b(8);
  for (int i = 0; i < 8; i++) b[size_t(i)] = uint8_t(v >> (56 - 8 * i));
  return Attribute{type, b};
}

std::optional<uint32_t> decode_u32(const Attribute& a) {
  if (a.value.size() != 4) return std::nullopt;
  return uint32_t(a.value[0]) << 24 | uint32_t(a.value[1]) << 16 | uint32_t(a.value[2]) << 8 | a.value[3];
}

std::optional<uint64_t> decode_u64(const Attribute& a) {
  if (a.value.size() != 8) return std::nullopt;
  uint64_t v = 0;
  for (uint8_t byte : a.value) v = v << 8 | byte;
  return v;
}

TransactionId random_txid() {
  // Must be unpredictable (RFC 8489 §5): a guessable txid lets an off-path
  // attacker inject a fake response. platform::fill_random is a CSPRNG.
  TransactionId t;
  platform::fill_random(t.data(), t.size());
  return t;
}

const char* attr_name(uint16_t type) {
  switch (type) {
    case kAttrMappedAddress: return "MAPPED-ADDRESS";
    case kAttrXorMappedAddress: return "XOR-MAPPED-ADDRESS";
    case kAttrSoftware: return "SOFTWARE";
    case kAttrFingerprint: return "FINGERPRINT";
    case kAttrUsername: return "USERNAME";
    case kAttrMessageIntegrity: return "MESSAGE-INTEGRITY";
    case kAttrErrorCode: return "ERROR-CODE";
    case kAttrPriority: return "PRIORITY";
    case kAttrUseCandidate: return "USE-CANDIDATE";
    case kAttrIceControlled: return "ICE-CONTROLLED";
    case kAttrIceControlling: return "ICE-CONTROLLING";
    case 0x802B: return "RESPONSE-ORIGIN";
    case 0x802C: return "OTHER-ADDRESS";
    default: return "unknown";
  }
}

}  // namespace wr::stun
