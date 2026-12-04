// pc/wire.h — a Message as BYTES: what travels between the two parts when they
// are split (two programs, or two chips).
//
// Inside one program a Message is a C++ struct. Across a wire both ends must
// agree on every byte, and they may be different machines (a RISC-V ESP32-P4
// and a C6, or a Linux board and an ESP32) built by different compilers. So
// the layout is DEFINED here, never "whatever the struct looks like in memory".
//
//   message = version(1) type(1) fields...
//
//   version  = 1. A receiver that sees another number drops the message.
//   type     = pc::MessageType (the numbers in pc/messages.h)
//   fields, by type:
//     Offer, Answer     sdp: str32
//     Candidate         candidate: str16, sdp_mid: str16, sdp_mline_index: u16,
//                       username_fragment: str16
//     IceServers        policy: u8 (0 all, 1 relay), count: u8,
//                       count x { host: str16, port: u16 }
//     EndOfCandidates, RequestOffer, Bye, Ready     (nothing)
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

constexpr uint8_t kWireVersion = 1;
constexpr size_t kMaxWireSdp = 64 * 1024;  // same limit as the SDP parser
constexpr size_t kMaxWireString = 1024;
constexpr size_t kMaxWireIceServers = 16;

Bytes encode(const Message& m);
std::optional<Message> decode(const uint8_t* data, size_t len, std::string* error = nullptr);
inline std::optional<Message> decode(const Bytes& b, std::string* error = nullptr) {
  return decode(b.data(), b.size(), error);
}

}  // namespace wr::pc
