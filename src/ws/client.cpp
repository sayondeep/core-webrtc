// client.cpp — the WebSocket client side, sans I/O (Step R4a). See client.h.

#include "ws/client.h"

#include <cctype>

#include "core/base64.h"
#include "platform/platform.h"

namespace wr::ws {

namespace {

constexpr uint16_t kCloseAbnormal = 1006;  // never sent on the wire: "it just stopped" (§7.4.1)

bool contains_token(const std::string* value, const char* token) {
  // "Upgrade" / "upgrade" / "keep-alive, Upgrade": a case-insensitive search is enough here.
  if (!value) return false;
  std::string v = *value, t = token;
  for (char& c : v) c = char(std::tolower(static_cast<unsigned char>(c)));
  for (char& c : t) c = char(std::tolower(static_cast<unsigned char>(c)));
  return v.find(t) != std::string::npos;
}

}  // namespace

Client::Client(Events events) : ev_(std::move(events)) {}

void Client::start(const std::string& host, const std::string& target,
                   const std::vector<std::pair<std::string, std::string>>& extra_headers) {
  // A fresh 16-byte nonce per connection (§4.1): the server's Accept must be made from it.
  uint8_t nonce[16];
  platform::fill_random(nonce, sizeof nonce);
  key_ = base64_encode(nonce, sizeof nonce);

  http::Request r;
  r.method = "GET";
  r.target = target;
  r.headers = {{"Host", host},
               {"Upgrade", "websocket"},
               {"Connection", "Upgrade"},
               {"Sec-WebSocket-Key", key_},
               {"Sec-WebSocket-Version", "13"}};
  for (const auto& h : extra_headers) r.headers.push_back(h);
  out_ += r.serialize();
  state_ = State::upgrading;
}

void Client::receive(const uint8_t* data, size_t size) {
  if (state_ == State::upgrading) {
    const http::ParseStatus st = upgrade_.feed(data, size);
    if (st == http::ParseStatus::NeedMore) return;
    if (st == http::ParseStatus::Error) return fail("the upgrade answer is not HTTP", kCloseProtocolError);
    const http::Response& r = upgrade_.response();
    if (r.status != 101) {
      return fail("the server refused the upgrade: " + std::to_string(r.status) + " " + r.reason, kCloseProtocolError,
                  r);
    }
    if (!contains_token(r.header("Upgrade"), "websocket") || !contains_token(r.header("Connection"), "upgrade")) {
      return fail("101 without Upgrade: websocket / Connection: Upgrade", kCloseProtocolError, r);
    }
    const std::string* accept = r.header("Sec-WebSocket-Accept");
    if (!accept || *accept != accept_key(key_)) {
      return fail("Sec-WebSocket-Accept does not match our key", kCloseProtocolError, r);
    }
    state_ = State::open;
    // Frames may have come in the same read as the 101.
    const std::string rest = upgrade_.take_leftover();
    frames_.feed(reinterpret_cast<const uint8_t*>(rest.data()), rest.size());
    if (ev_.on_open) ev_.on_open();
    if (state_ == State::open || state_ == State::closing) handle_frames();
    return;
  }
  if (state_ != State::open && state_ != State::closing) return;
  frames_.feed(data, size);
  handle_frames();
}

void Client::handle_frames() {
  Frame f;
  for (;;) {
    if (state_ != State::open && state_ != State::closing) return;
    const FrameParser::Status st = frames_.next(f);
    if (st == FrameParser::Status::NeedMore) return;
    if (st == FrameParser::Status::Error) return fail("a malformed or masked frame from the server", frames_.error_code());

    switch (f.opcode) {
      case Opcode::Ping:
        send_frame(Opcode::Pong, f.payload);  // the same payload back (§5.5.3)
        break;
      case Opcode::Pong:
        if (ev_.on_pong) ev_.on_pong(f.payload);
        break;
      case Opcode::Close: {
        uint16_t code = 1005;  // "no status received"
        std::string reason;
        if (f.payload.size() >= 2) {
          code = uint16_t(uint8_t(f.payload[0]) << 8 | uint8_t(f.payload[1]));
          reason = f.payload.substr(2);
        }
        // Answer a close we did not start, then it is over (the server closes TCP).
        if (state_ == State::open) send_frame(Opcode::Close, close_payload(code == 1005 ? kCloseNormal : code));
        return finish(code, reason);
      }
      case Opcode::Text:
      case Opcode::Binary:
        if (assembling_) return fail("a new message inside a fragmented one", kCloseProtocolError);
        if (f.fin) {
          if (ev_.on_message) ev_.on_message(f.opcode == Opcode::Text, f.payload);
        } else {
          assembling_ = true;
          assembling_text_ = f.opcode == Opcode::Text;
          partial_ = f.payload;
        }
        break;
      case Opcode::Continuation:
        if (!assembling_) return fail("a continuation without a first fragment", kCloseProtocolError);
        partial_ += f.payload;
        if (partial_.size() > FrameParser::kMaxPayload) return fail("message too big", kCloseTooBig);
        if (f.fin) {
          assembling_ = false;
          std::string whole = std::move(partial_);
          partial_.clear();
          if (ev_.on_message) ev_.on_message(assembling_text_, whole);
        }
        break;
    }
  }
}

void Client::send_frame(Opcode op, const std::string& payload) {
  uint8_t mask[4];
  platform::fill_random(mask, sizeof mask);  // a new key for every frame (§5.3)
  out_ += encode_frame(op, payload, true, mask);
}

bool Client::send_text(const std::string& text) {
  if (state_ != State::open) return false;
  send_frame(Opcode::Text, text);
  return true;
}

bool Client::send_ping(const std::string& payload) {
  if (state_ != State::open || payload.size() > 125) return false;  // control frames: at most 125 bytes
  send_frame(Opcode::Ping, payload);
  return true;
}

void Client::close(uint16_t code, const std::string& reason) {
  if (state_ == State::open) {
    send_frame(Opcode::Close, close_payload(code, reason));
    state_ = State::closing;  // on_close when the server's close frame comes back
  } else if (state_ == State::upgrading || state_ == State::idle) {
    finish(code, reason);
  }
}

void Client::connection_lost(const std::string& why) {
  if (state_ == State::closed) return;
  finish(kCloseAbnormal, why);
}

void Client::fail(const std::string& why, uint16_t code, const http::Response& response) {
  if (state_ == State::closed) return;
  if (state_ == State::open) send_frame(Opcode::Close, close_payload(code));  // tell the server why, if we can
  if (ev_.on_error) ev_.on_error(why, response);
  finish(code, why);
}

void Client::finish(uint16_t code, const std::string& reason) {
  state_ = State::closed;
  if (ev_.on_close) ev_.on_close(code, reason);
}

std::string Client::take_output() {
  std::string out = std::move(out_);
  out_.clear();
  return out;
}

}  // namespace wr::ws
