// crc32.h — CRC-32 (the same one as Ethernet, zip, PNG; polynomial 0x04C11DB7).
//
// CRC is NOT security — it's an error-detection checksum. Where WebRTC uses it:
//
//   STUN FINGERPRINT attribute (RFC 8489 §14.7):
//     value = CRC32(message up to this attribute) XOR 0x5354554E   ("STUN" in ASCII)
//
//   Why? WebRTC sends STUN, DTLS and RTP on the SAME UDP port. FINGERPRINT lets a
//   receiver be certain a packet really is STUN and not an RTP packet that
//   happens to look like one. The XOR with "STUN" makes it differ from a CRC
//   that might appear in other protocols.
//
//   SCTP (DataChannel) uses a different CRC: CRC-32C (Castagnoli). We'll add it
//   in Track B3 (DataChannel).

#pragma once

#include <cstddef>
#include <cstdint>

namespace wr {

uint32_t crc32(const uint8_t* data, size_t len);

}  // namespace wr
