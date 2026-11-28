#include "ws/websocket.h"

#include <cctype>

#include "core/base64.h"
#include "crypto/sha1.h"

namespace wr::ws {

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------

std::string accept_key(const std::string& client_key) {
  static const char* kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";  // fixed by RFC 6455 §1.3
  std::string s = client_key + kGuid;
  Sha1::Digest d = Sha1::hash(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  return base64_encode(d.data(), d.size());
}

// Does a comma-separated header value contain this token (case-insensitive)?
// Needed because browsers send e.g. "Connection: keep-alive, Upgrade".
static bool has_token(const std::string& value, const std::string& token) {
  size_t pos = 0;
  while (pos <= value.size()) {
    size_t comma = value.find(',', pos);
    if (comma == std::string::npos) comma = value.size();
    size_t b = pos, e = comma;
    while (b < e && (value[b] == ' ' || value[b] == '\t')) b++;
    while (e > b && (value[e - 1] == ' ' || value[e - 1] == '\t')) e--;
    if (e - b == token.size()) {
      bool same = true;
      for (size_t i = 0; i < token.size(); i++)
        if (std::tolower(static_cast<unsigned char>(value[b + i])) != token[i]) same = false;
      if (same) return true;
    }
    pos = comma + 1;
  }
  return false;
}

bool is_upgrade(const http::Request& req) {
  if (req.method != "GET") return false;
  const std::string* upgrade = req.header("Upgrade");
  const std::string* connection = req.header("Connection");
  const std::string* version = req.header("Sec-WebSocket-Version");
  const std::string* key = req.header("Sec-WebSocket-Key");
  if (!upgrade || !connection || !version || !key) return false;
  if (!has_token(*upgrade, "websocket")) return false;
  if (!has_token(*connection, "upgrade")) return false;
  if (*version != "13") return false;  // the only version in use
  // The key must be 16 random bytes in Base64 (24 characters).
  auto raw = base64_decode(*key);
  return raw && raw->size() == 16;
}

http::Response handshake_response(const http::Request& req) {
  if (!is_upgrade(req)) return http::text_response(400, "Bad Request", "not a WebSocket upgrade\n");
  http::Response r;
  r.status = 101;
  r.reason = "Switching Protocols";
  r.headers.emplace_back("Upgrade", "websocket");
  r.headers.emplace_back("Connection", "Upgrade");
  r.headers.emplace_back("Sec-WebSocket-Accept", accept_key(*req.header("Sec-WebSocket-Key")));
  return r;
}

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

FrameParser::Status FrameParser::next(Frame& out) {
  if (error_code_) return Status::Error;
  auto fail = [&](uint16_t code) {
    error_code_ = code;
    return Status::Error;
  };
  const auto* p = reinterpret_cast<const uint8_t*>(buf_.data());
  size_t have = buf_.size();
  if (have < 2) return Status::NeedMore;

  // Byte 0: FIN, RSV1-3, opcode
  bool fin = p[0] & 0x80;
  if (p[0] & 0x70) return fail(kCloseProtocolError);  // RSV bits need a negotiated extension
  uint8_t op = p[0] & 0x0F;
  if (!(op <= 0x2 || (op >= 0x8 && op <= 0xA))) return fail(kCloseProtocolError);

  // Byte 1: MASK, 7-bit length
  bool masked = p[1] & 0x80;
  if (masked != require_mask_) return fail(kCloseProtocolError);
  uint64_t len = p[1] & 0x7F;
  size_t pos = 2;

  if (len == 126) {  // 16-bit length follows
    if (have < pos + 2) return Status::NeedMore;
    len = uint64_t(p[pos]) << 8 | p[pos + 1];
    pos += 2;
  } else if (len == 127) {  // 64-bit length follows
    if (have < pos + 8) return Status::NeedMore;
    len = 0;
    for (int i = 0; i < 8; i++) len = len << 8 | p[pos + i];
    pos += 8;
  }

  // Control frames (close/ping/pong) must be short and unfragmented (§5.5).
  if (is_control(Opcode(op)) && (len > 125 || !fin)) return fail(kCloseProtocolError);
  // Check the claimed length BEFORE waiting for (or allocating) that many bytes.
  if (len > kMaxPayload) return fail(kCloseTooBig);

  uint8_t key[4] = {0, 0, 0, 0};
  if (masked) {
    if (have < pos + 4) return Status::NeedMore;
    for (int i = 0; i < 4; i++) key[i] = p[pos + i];
    pos += 4;
  }
  if (have < pos + len) return Status::NeedMore;  // payload still arriving

  out.fin = fin;
  out.opcode = Opcode(op);
  out.masked = masked;
  out.payload.assign(buf_, pos, size_t(len));
  if (masked)
    for (size_t i = 0; i < out.payload.size(); i++) out.payload[i] = char(out.payload[i] ^ key[i % 4]);

  buf_.erase(0, pos + size_t(len));  // the rest belongs to the next frame
  return Status::Frame;
}

std::string encode_frame(Opcode opcode, const std::string& payload, bool fin, const uint8_t* mask) {
  std::string out;
  out.push_back(char((fin ? 0x80 : 0x00) | uint8_t(opcode)));

  uint8_t mask_bit = mask ? 0x80 : 0x00;
  size_t len = payload.size();
  if (len <= 125) {
    out.push_back(char(mask_bit | len));
  } else if (len <= 0xFFFF) {
    out.push_back(char(mask_bit | 126));
    out.push_back(char(len >> 8));
    out.push_back(char(len));
  } else {
    out.push_back(char(mask_bit | 127));
    for (int i = 7; i >= 0; i--) out.push_back(char(uint64_t(len) >> (8 * i)));
  }

  if (mask) {
    out.append(reinterpret_cast<const char*>(mask), 4);
    for (size_t i = 0; i < len; i++) out.push_back(char(payload[i] ^ mask[i % 4]));
  } else {
    out += payload;
  }
  return out;
}

std::string close_payload(uint16_t code, const std::string& reason) {
  std::string p;
  p.push_back(char(code >> 8));
  p.push_back(char(code));
  p += reason;
  return p;
}

}  // namespace wr::ws
