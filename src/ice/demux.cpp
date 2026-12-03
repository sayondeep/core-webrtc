#include "ice/demux.h"

namespace wr::ice {

const char* kind_name(PacketKind k) {
  switch (k) {
    case PacketKind::Stun: return "STUN";
    case PacketKind::Dtls: return "DTLS";
    case PacketKind::Rtp: return "RTP";
    case PacketKind::Rtcp: return "RTCP";
    case PacketKind::Unknown: break;
  }
  return "unknown";
}

PacketKind classify(const uint8_t* data, size_t len) {
  if (!data || len == 0) return PacketKind::Unknown;
  uint8_t b = data[0];
  if (b <= 3) return len >= kMinStun ? PacketKind::Stun : PacketKind::Unknown;
  if (b >= 20 && b <= 63) return len >= kMinDtls ? PacketKind::Dtls : PacketKind::Unknown;
  if (b >= 128 && b <= 191) {
    if (len < 2) return PacketKind::Unknown;
    // RFC 5761 §4: second byte 192..223 is an RTCP packet type.
    if (data[1] >= 192 && data[1] <= 223) return len >= kMinRtcp ? PacketKind::Rtcp : PacketKind::Unknown;
    return len >= kMinRtp ? PacketKind::Rtp : PacketKind::Unknown;
  }
  return PacketKind::Unknown;  // ZRTP, TURN channel data, or noise
}

static uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}

static std::string hex32(uint32_t v) {
  static const char* digits = "0123456789abcdef";
  std::string s = "0x";
  for (int shift = 28; shift >= 0; shift -= 4) s += digits[(v >> shift) & 15];
  return s;
}

// DTLS record header (RFC 6347 §4.1), 13 bytes:
//   type(1) version(2) epoch(2) sequence(6) length(2), then the fragment.
// A handshake fragment starts with its message type (RFC 6347 §4.2.2).
static std::string describe_dtls(const uint8_t* d, size_t len) {
  std::string s = "DTLS ";
  switch (d[0]) {
    case 20: s += "change-cipher-spec"; break;
    case 21: s += "alert"; break;
    case 22: s += "handshake"; break;
    case 23: s += "application-data"; break;
    default: s += "content type " + std::to_string(d[0]); break;
  }
  uint16_t epoch = be16(d + 3);
  // Epoch 0 is still plain text, so the handshake message type is readable.
  if (d[0] == 22 && epoch == 0 && len > kMinDtls) {
    switch (d[13]) {
      case 1: s += " ClientHello"; break;
      case 2: s += " ServerHello"; break;
      case 3: s += " HelloVerifyRequest"; break;
      case 11: s += " Certificate"; break;
      case 12: s += " ServerKeyExchange"; break;
      case 13: s += " CertificateRequest"; break;
      case 14: s += " ServerHelloDone"; break;
      case 15: s += " CertificateVerify"; break;
      case 16: s += " ClientKeyExchange"; break;
      case 20: s += " Finished"; break;
      default: s += " message " + std::to_string(d[13]); break;
    }
  }
  // DTLS versions count DOWN and are stored inverted: 0xfeff = 1.0, 0xfefd = 1.2.
  uint16_t version = be16(d + 1);
  s += ", record version ";
  if (version == 0xfeff) s += "DTLS 1.0";
  else if (version == 0xfefd) s += "DTLS 1.2";
  else s += hex32(version);
  s += ", epoch " + std::to_string(epoch);
  return s;
}

// RTP fixed header (RFC 3550 §5.1), 12 bytes:
//   V(2) P X CC(4) | M PT(7) | sequence(16) | timestamp(32) | SSRC(32)
static std::string describe_rtp(const uint8_t* d) {
  std::string s = "RTP pt=" + std::to_string(d[1] & 0x7f) + " seq=" + std::to_string(be16(d + 2)) +
                  " ts=" + std::to_string(be32(d + 4)) + " ssrc=" + hex32(be32(d + 8));
  if (d[1] & 0x80) s += " marker";
  return s;
}

// RTCP header (RFC 3550 §6.4.1): V(2) P count(5) | packet type(8) | length(16) | SSRC(32)
static std::string describe_rtcp(const uint8_t* d) {
  const char* name = "";
  switch (d[1]) {
    case 200: name = "SR "; break;     // sender report
    case 201: name = "RR "; break;     // receiver report
    case 202: name = "SDES "; break;   // source description (CNAME)
    case 203: name = "BYE "; break;
    case 204: name = "APP "; break;
    case 205: name = "RTPFB "; break;  // transport feedback: NACK, TWCC (RFC 4585)
    case 206: name = "PSFB "; break;   // payload feedback: PLI, FIR, REMB
    case 207: name = "XR "; break;     // extended reports
    default: break;
  }
  return std::string("RTCP ") + name + "(" + std::to_string(d[1]) + ")";
}

std::string describe_packet(const uint8_t* data, size_t len) {
  std::string s;
  switch (classify(data, len)) {
    case PacketKind::Stun: s = "STUN"; break;
    case PacketKind::Dtls: s = describe_dtls(data, len); break;
    case PacketKind::Rtp: s = describe_rtp(data); break;
    case PacketKind::Rtcp: s = describe_rtcp(data); break;
    case PacketKind::Unknown:
      s = "unknown";
      if (len) s += " (first byte " + std::to_string(data[0]) + ")";
      break;
  }
  return s + ", " + std::to_string(len) + " bytes";
}

}  // namespace wr::ice
