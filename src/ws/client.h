// client.h — the WebSocket CLIENT side (RFC 6455), sans I/O. Step R4a.
//
// Step 11 built the server (websocket.h, server.h). The camera's KVS signaling
// (R4b) is the other way round: the camera CONNECTS to AWS's WebSocket
// endpoint and keeps the connection open, waiting for viewers' offers. What a
// client does differently:
//
//   1. It speaks first: an HTTP GET with "Upgrade: websocket" and a fresh
//      random Sec-WebSocket-Key (16 bytes, base64). The answer must be
//      "101 Switching Protocols" with Sec-WebSocket-Accept = base64(SHA-1(key +
//      GUID)): proof the server understood WebSocket, not a cached HTTP page.
//      Anything else (403 from AWS: a bad signature) ends it, status and body
//      reported.
//   2. It MASKS every frame it sends: a new random 4-byte key per frame,
//      payload[i] ^= key[i % 4] (§5.3). The server never masks, and a masked
//      frame from the server is a protocol error.
//   3. It answers the server's pings with pongs (same payload), may send its
//      own pings (KVS closes a silent connection), and closes with a close
//      frame of its own, answering the server's.
//
// SANS I/O, like tls::Session and http2::Connection: start() and send_*()
// produce bytes (take_output()), receive() takes the server's bytes, events
// report what happened. The same object runs over a TCP socket in a test, or
// inside TLS to AWS (R4b).

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "http/http.h"
#include "ws/websocket.h"

namespace wr::ws {

class Client {
 public:
  struct Events {
    std::function<void()> on_open;  // the 101 arrived and checked out
    // A whole message (fragments already joined).
    std::function<void(bool is_text, const std::string& payload)> on_message;
    std::function<void(const std::string& payload)> on_pong;
    // The connection is over: the server's close code and reason, or our own
    // (1006 "abnormal" when it was never cleanly closed). After it, nothing more.
    std::function<void(uint16_t code, const std::string& reason)> on_close;
    // The upgrade was refused (`response` is the server's answer) or the
    // server broke the protocol. on_close follows.
    std::function<void(const std::string& why, const http::Response& response)> on_error;
  };

  explicit Client(Events events);

  // The upgrade request goes to the output. `target` is the path and query
  // ("/?X-Amz-ChannelARN=...&X-Amz-Signature=..."); `extra_headers` are sent as given.
  void start(const std::string& host, const std::string& target,
             const std::vector<std::pair<std::string, std::string>>& extra_headers = {});

  // Bytes from the server, any amount, split anywhere.
  void receive(const uint8_t* data, size_t size);
  // The connection ended underneath (TCP or TLS closed): on_close(1006) unless already closed.
  void connection_lost(const std::string& why);

  // False before the 101 or after closing.
  bool send_text(const std::string& text);
  bool send_ping(const std::string& payload = "");
  // Our closing handshake: a close frame; on_close comes when the server's arrives.
  void close(uint16_t code = kCloseNormal, const std::string& reason = "");

  std::string take_output();
  bool has_output() const { return !out_.empty(); }

  bool open() const { return state_ == State::open; }
  bool closed() const { return state_ == State::closed; }
  const std::string& key() const { return key_; }  // Sec-WebSocket-Key (tests)

 private:
  enum class State { idle, upgrading, open, closing, closed };
  void handle_frames();
  void send_frame(Opcode op, const std::string& payload);
  void fail(const std::string& why, uint16_t code, const http::Response& response = {});
  void finish(uint16_t code, const std::string& reason);

  Events ev_;
  State state_ = State::idle;
  std::string key_;
  http::ResponseParser upgrade_;
  FrameParser frames_{false};  // the server's frames must NOT be masked
  bool assembling_ = false;
  bool assembling_text_ = false;
  std::string partial_;
  std::string out_;
};

}  // namespace wr::ws
