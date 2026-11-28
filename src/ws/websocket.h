// websocket.h — the WebSocket protocol (RFC 6455), server side. Step 11.
//
// HTTP is request -> response: the server can never speak first. Signaling
// needs the opposite: the server must PUSH an offer or an ICE candidate to a
// peer the moment it arrives. WebSocket gives a long-lived, two-way MESSAGE
// channel over one TCP connection — and it works from any browser.
//
// ---------------------------------------------------------------------------
// 1. The handshake — WebSocket starts life as an HTTP request (RFC 6455 §4)
// ---------------------------------------------------------------------------
//
//   GET /ws HTTP/1.1                            HTTP/1.1 101 Switching Protocols
//   Upgrade: websocket                          Upgrade: websocket
//   Connection: Upgrade                         Connection: Upgrade
//   Sec-WebSocket-Version: 13                   Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=
//   Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==
//
//   Accept = base64( SHA1( Key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11" ) )
//
// The fixed GUID proves the server really understands WebSocket (a plain HTTP
// server or a cache could not have produced that value). It is NOT security.
// After the 101 response the same TCP connection carries frames, not HTTP.
//
// ---------------------------------------------------------------------------
// 2. Frames — WebSocket's answer to "TCP has no message boundaries" (§5.2)
// ---------------------------------------------------------------------------
//
//    0                   1                   2                   3
//    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//   +-+-+-+-+-------+-+-------------+-------------------------------+
//   |F|R|R|R| opcode|M| Payload len |    Extended payload length    |
//   |I|S|S|S|  (4)  |A|     (7)     |   (16 bits if len == 126,     |
//   |N|V|V|V|       |S|             |    64 bits if len == 127)     |
//   | |1|2|3|       |K|             |                               |
//   +-+-+-+-+-------+-+-------------+-------------------------------+
//   |  Masking key (32 bits, only if MASK = 1)  |  Payload ...      |
//   +-------------------------------------------+-------------------+
//
//   FIN     1 = last frame of the message (a message may span several frames)
//   opcode  1 text, 2 binary, 0 continuation, 8 close, 9 ping, 10 pong
//   length  0–125 inline; 126 -> next 2 bytes; 127 -> next 8 bytes
//   MASK    client -> server frames MUST be masked; server -> client MUST NOT
//
// Masking: payload[i] ^= key[i % 4], with a fresh random key per frame.
// It is not encryption (the key is right there in the frame). It exists so a
// malicious web page cannot make a browser emit bytes of its choosing on the
// wire, which could poison old HTTP proxies that misread the stream.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "http/http.h"

namespace wr::ws {

// ---- Handshake ---------------------------------------------------------------

// base64(SHA1(key + GUID)) — the value for Sec-WebSocket-Accept.
std::string accept_key(const std::string& client_key);

// Is this HTTP request a valid WebSocket upgrade?
bool is_upgrade(const http::Request& req);

// 101 Switching Protocols for a valid upgrade, otherwise 400.
http::Response handshake_response(const http::Request& req);

// ---- Frames --------------------------------------------------------------------

enum class Opcode : uint8_t {
  Continuation = 0x0,
  Text = 0x1,
  Binary = 0x2,
  Close = 0x8,
  Ping = 0x9,
  Pong = 0xA,
};

inline bool is_control(Opcode op) { return (uint8_t(op) & 0x8) != 0; }

struct Frame {
  bool fin = true;
  Opcode opcode = Opcode::Text;
  bool masked = false;
  std::string payload;  // already unmasked
};

// Close status codes (§7.4.1)
constexpr uint16_t kCloseNormal = 1000;
constexpr uint16_t kCloseProtocolError = 1002;
constexpr uint16_t kCloseTooBig = 1009;

// Incremental frame parser: feed() bytes exactly as TCP delivered them, then
// call next() until it stops returning Frame.
class FrameParser {
 public:
  static constexpr size_t kMaxPayload = 1024 * 1024;

  enum class Status { NeedMore, Frame, Error };

  // A server requires masked frames; a client would require unmasked ones.
  explicit FrameParser(bool require_mask = true) : require_mask_(require_mask) {}

  void feed(const uint8_t* data, size_t len) { buf_.append(reinterpret_cast<const char*>(data), len); }
  Status next(Frame& out);

  // Why next() returned Error: the close code to send back.
  uint16_t error_code() const { return error_code_; }

 private:
  std::string buf_;
  bool require_mask_;
  uint16_t error_code_ = 0;
};

// Build one frame. mask == nullptr -> unmasked (server -> client).
// A 4-byte mask is only needed when acting as a client (and in tests).
std::string encode_frame(Opcode opcode, const std::string& payload, bool fin = true,
                         const uint8_t* mask = nullptr);

// Close frame payload: 2-byte status code (big-endian) + optional UTF-8 reason.
std::string close_payload(uint16_t code, const std::string& reason = "");

}  // namespace wr::ws
