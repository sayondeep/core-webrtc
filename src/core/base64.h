// base64.h — Base64 encoding (RFC 4648 §4).
//
// Base64 turns arbitrary bytes into text using 64 safe characters, so binary
// data can travel inside text protocols: 3 bytes (24 bits) become 4 characters
// (6 bits each). If the input isn't a multiple of 3, '=' pads the output.
//
//   "foo"  (66 6f 6f)  ->  "Zm9v"
//   "fo"               ->  "Zm8="      one '=' : 2 bytes in the last group
//   "f"                ->  "Zg=="      two '=' : 1 byte in the last group
//
// Where WebRTC needs it:
//   - WebSocket handshake: Sec-WebSocket-Key / Sec-WebSocket-Accept   (Step 11)
//   - SDP: H.264 parameter sets in sprop-parameter-sets              (later)
//   - TURN/REST credentials, some signaling payloads

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "core/bytes.h"

namespace wr {

std::string base64_encode(const uint8_t* data, size_t len);

// Returns nullopt for anything that is not valid, padded Base64.
std::optional<Bytes> base64_decode(const std::string& text);

}  // namespace wr
