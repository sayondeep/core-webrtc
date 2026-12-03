// ice/demux.h — one UDP port, four protocols: which packet is which? (RFC 7983)
//
// A WebRTC call uses ONE socket pair for everything (BUNDLE + rtcp-mux), so a
// NAT has to be opened only once:
//
//     STUN    connectivity and consent checks            (Steps 16-17)
//     DTLS    the handshake that creates the media keys  (Step 20)
//     SRTP    encrypted video and audio                  (Step 22)
//     SRTCP   encrypted reports and feedback             (Step 22)
//
// No port number tells them apart any more, so the receiver looks at the FIRST
// BYTE. That works because each protocol happens to start differently:
//
//     first byte    protocol       why this range
//     ----------    --------       --------------
//       0 ..   3    STUN           header starts with two zero bits, then the
//                                  14-bit message type; all types in use are small
//      16 ..  19    (ZRTP)         not used in WebRTC                  -> Unknown
//      20 ..  63    DTLS           the record's "content type": 20 change-cipher-
//                                  spec, 21 alert, 22 handshake, 23 application data
//      64 ..  79    (TURN channel) only between a client and its TURN server -> Unknown
//     128 .. 191    RTP or RTCP    top two bits are the RTP version, always 2 ("10")
//     anything else                                                    -> Unknown
//
// RTP and RTCP share a range. They differ in the SECOND byte (RFC 5761 §4):
//
//     RTP    | M |    payload type (7 bits) |      e.g. 96 = our H.264
//     RTCP   |       packet type (8 bits)   |      200 SR, 201 RR, 205/206 feedback ...
//
// RTCP packet types sit in 192..223. Read as an RTP header, that is "marker bit
// set, payload type 64..95" — which is why RTP never uses payload types 64..95.
//
// This file only LOOKS at packets. Who may send them, and where they go next,
// is decided by the ICE agent (agent.h, "Step 18").

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace wr::ice {

enum class PacketKind : uint8_t { Stun, Dtls, Rtp, Rtcp, Unknown };
constexpr size_t kPacketKinds = 5;

const char* kind_name(PacketKind k);

// The smallest packet each protocol can have. Anything shorter is Unknown,
// whatever its first byte says: no later layer has to re-check these.
constexpr size_t kMinStun = 20;  // the STUN header
constexpr size_t kMinDtls = 13;  // the DTLS record header
constexpr size_t kMinRtp = 12;   // the fixed RTP header
constexpr size_t kMinRtcp = 8;   // RTCP header + sender SSRC

// RFC 7983 §7. Never trusts the input: any bytes, any length.
PacketKind classify(const uint8_t* data, size_t len);

// One line for the log, e.g.
//   "DTLS handshake ClientHello, record version DTLS 1.0, epoch 0, 157 bytes"
//   "RTP pt=96 seq=4660 ts=305419896 ssrc=0xdeadbeef marker, 1200 bytes"
//   "RTCP RR (201), 32 bytes"
// It reads only the fixed headers that classify() has already length-checked.
std::string describe_packet(const uint8_t* data, size_t len);

}  // namespace wr::ice
