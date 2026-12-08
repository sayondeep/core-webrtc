// connection.h — Step C1.16: the rules of an HTTP/2 connection (RFC 9113 §3.4, §5.4, §6).
//
// SANS-I/O: no sockets in here. Bytes from the peer go in (receive()), bytes
// to send come out (take_output()), and what happened is told through
// callbacks. The same code then runs in unit tests, behind a TCP socket on the
// Mac, behind TLS on the P4 (C1.19).
//
// What a connection does by itself:
//   - the preface: a client sends it; a server checks it, byte for byte;
//   - SETTINGS: both sides send theirs first; each side applies the peer's and
//     answers with an empty SETTINGS + ACK (§6.5.3);
//   - PING: answered with the same 8 bytes and ACK;
//   - GOAWAY: noted, and sent with an error code when the peer breaks a rule;
//   - a header block split over HEADERS + CONTINUATION frames is put together;
//   - received body bytes are given back to the flow-control windows at once
//     (WINDOW_UPDATE), so a peer never stalls on us. (Respecting the PEER's
//     windows when we send is C1.18; bodies stay below 64 KB until then.)
//
// A broken rule is a CONNECTION ERROR (§5.4.1): a GOAWAY with the error code
// goes out, the connection is closed, and later input is ignored.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "core/bytes.h"
#include "http2/frame.h"

namespace wr::http2 {

enum class Role { client, server };

// SETTINGS values, with the defaults every peer starts from (§6.5.2).
struct Settings {
  uint32_t header_table_size = 4096;
  bool enable_push = true;
  uint32_t max_concurrent_streams = 0xffffffff;  // "unlimited" until stated
  uint32_t initial_window_size = kDefaultWindow;
  uint32_t max_frame_size = kDefaultMaxFrameSize;
  uint32_t max_header_list_size = 0xffffffff;
};

class Connection {
 public:
  struct Events {
    // A complete header block (HPACK-encoded, decoded in C1.17) arrived on `stream`.
    std::function<void(uint32_t stream, const Bytes& block, bool end_stream)> on_headers;
    std::function<void(uint32_t stream, const uint8_t* data, size_t size, bool end_stream)> on_data;
    std::function<void(const Settings& peer)> on_settings;   // the peer's settings, applied
    std::function<void()> on_settings_ack;                   // the peer took ours
    std::function<void(const std::array<uint8_t, 8>&)> on_ping_ack;
    std::function<void(uint32_t last_stream, Error error, const std::string& debug)> on_goaway;
    std::function<void(uint32_t stream, Error error)> on_rst_stream;
    std::function<void(const Frame& frame)> on_frame;        // every frame received, first (for tools)
  };

  // `local`: what we tell the peer. A client always says ENABLE_PUSH 0.
  Connection(Role role, Events events, Settings local = Settings());

  // The opening bytes: a client's preface, then our SETTINGS (a server sends its
  // SETTINGS as its first frame too, §3.4).
  void start();

  // Bytes from the peer, in order, any amount. False once the connection is
  // closed (a GOAWAY may be waiting in the output).
  bool receive(const uint8_t* data, size_t size);

  // What to send, in order; taking it empties the buffer.
  Bytes take_output();
  bool has_output() const { return !out_.empty(); }

  void ping(const std::array<uint8_t, 8>& data);
  void goaway(Error error, const std::string& debug = "");  // and close
  void send_headers(uint32_t stream, const Bytes& block, bool end_stream);
  void send_data(uint32_t stream, const uint8_t* data, size_t size, bool end_stream);
  void send_rst_stream(uint32_t stream, Error error);
  // The next stream we may open: odd for a client (1, 3, 5 ...), even for a server.
  uint32_t open_stream();

  bool closed() const { return closed_; }
  Error error() const { return error_; }           // why we closed (no_error after a clean goaway)
  const std::string& error_text() const { return error_text_; }
  const Settings& peer_settings() const { return peer_; }
  bool peer_settings_received() const { return peer_settings_received_; }
  bool settings_acked() const { return settings_acked_; }
  bool peer_going_away() const { return peer_goaway_; }

 private:
  bool fail(Error error, const std::string& text);
  bool handle(const Frame& f);
  bool handle_settings(const Frame& f);
  bool handle_headers(const Frame& f);
  bool handle_data(const Frame& f);

  Role role_;
  Events ev_;
  Settings local_, peer_;
  FrameReader reader_;
  Bytes out_;
  size_t preface_seen_ = 0;          // server: preface bytes checked so far
  bool first_frame_ = true;          // the peer's first frame must be SETTINGS
  bool peer_settings_received_ = false, settings_acked_ = false, peer_goaway_ = false;
  bool closed_ = false;
  Error error_ = Error::no_error;
  std::string error_text_;
  uint32_t next_stream_;
  uint32_t last_peer_stream_ = 0;    // highest stream the peer opened (GOAWAY says it)
  // A header block in progress (HEADERS without END_HEADERS): only CONTINUATION
  // on the same stream may follow.
  uint32_t block_stream_ = 0;
  bool block_end_stream_ = false;
  Bytes block_;
};

}  // namespace wr::http2
