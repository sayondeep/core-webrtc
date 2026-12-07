// pc/wire.h — a Message as BYTES: what travels between the two parts when they
// are split (two programs, or two chips).
//
// Inside one program a Message is a C++ struct. Across a wire both ends must
// agree on every byte, and they may be different machines (a RISC-V ESP32-P4
// and a C6, or a Linux board and an ESP32) built by different compilers. So
// the layout is DEFINED here, never "whatever the struct looks like in memory".
//
//   message = version(1) type(1) session(u16) fields...
//
//   version  = 2 (Step 38 added the session and the Bye reason; 1 was Steps
//              17b-37). A receiver that sees another number drops the
//              message: both parts are always built from the same sources.
//   type     = pc::MessageType (the numbers in pc/messages.h)
//   session  = pc::SessionId: which viewer's session (0 for IceServers,
//              Ready, Hello: they are about the device, not a session)
//   fields, by type:
//     Offer, Answer     sdp: str32
//     Candidate         candidate: str16, sdp_mid: str16, sdp_mline_index: u16,
//                       username_fragment: str16
//     Bye               reason: u8 (pc::EndReason; a number this build does
//                       not know is read as Unknown — the session ends anyway)
//     IceServers        policy: u8 (0 all, 1 relay), count: u8,
//                       count x { host: str16, port: u16 }
//     Ready             epoch: u32, max_sessions: u8
//     Hello             epoch: u32
//     EndOfCandidates, RequestOffer     (nothing)
//
//   u16 / u32  big-endian ("network order", like STUN and RTP)
//   str16      u16 length + that many bytes        str32   u32 length + bytes
//
// A decoder must consume the message exactly: leftover bytes are an error.
// Everything is bounded (the other part may be buggy, or the wire noisy).
//
// This is the smallest thing that works. Protobuf or CBOR would do the same
// job; writing it by hand shows what such formats are made of.

#pragma once

#include <optional>
#include <string>

#include "core/bytes.h"
#include "pc/parts.h"

namespace wr::pc {

constexpr uint8_t kWireVersion = 2;
constexpr size_t kMaxWireSdp = 64 * 1024;  // same limit as the SDP parser
constexpr size_t kMaxWireString = 1024;
constexpr size_t kMaxWireIceServers = 16;

Bytes encode(const Message& m);
std::optional<Message> decode(const uint8_t* data, size_t len, std::string* error = nullptr);
inline std::optional<Message> decode(const Bytes& b, std::string* error = nullptr) {
  return decode(b.data(), b.size(), error);
}

}  // namespace wr::pc
