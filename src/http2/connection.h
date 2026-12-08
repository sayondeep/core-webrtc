// connection.h — Steps C1.16 and C1.18a: the rules of an HTTP/2 connection
// (RFC 9113 §3.4, §5, §6).
//
// SANS-I/O: no sockets in here. Bytes from the peer go in (receive()), bytes
// to send come out (take_output()), and what happened is told through
// callbacks. The same code then runs in unit tests, behind a TCP socket on the
// Mac, behind TLS on the P4 (C1.19).
//
// What a connection does by itself (C1.16):
//   - the preface: a client sends it; a server checks it, byte for byte;
//   - SETTINGS: both sides send theirs first; each applies the peer's and ACKs;
//   - PING: answered with the same 8 bytes; GOAWAY: noted, or sent with a code;
//   - a header block split over HEADERS + CONTINUATION is put together.
//
// STREAMS (C1.18a, §5.1). Every request is a stream with a life:
//
//              send/recv HEADERS
//     idle ─────────────────────► open ──── send END_STREAM ──► half-closed (local)
//                                  │                                  │
//                         recv END_STREAM                    recv END_STREAM
//                                  ▼                                  ▼
//                       half-closed (remote) ── send END_STREAM ──► closed  ◄── RST_STREAM (either side)
//
// "half-closed (remote)": the peer has finished sending; we may still answer.
// A frame that does not fit the state is an error — for the STREAM (RST_STREAM,
// the connection lives on) or for the CONNECTION (GOAWAY), as §5.1 and §6 say.
//
// FLOW CONTROL (C1.18a, §5.2, §6.9). A receiver limits how much DATA it can be
// sent: one window for the connection and one per stream, 65535 bytes at first.
// Sending DATA uses up both; WINDOW_UPDATE gives room back; a new
// SETTINGS_INITIAL_WINDOW_SIZE shifts every stream's window by the difference
// (it may go NEGATIVE: then nothing is sent until updates lift it). DATA that
// does not fit waits here, per stream, and goes out — fairly, stream by stream —
// as room appears. Only DATA counts; HEADERS and the rest are never held back.
// Our own windows: received bytes are given back at once (WINDOW_UPDATE), so a
// peer never stalls on us; more than the window is a FLOW_CONTROL_ERROR.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include "core/bytes.h"
#include "http2/frame.h"

namespace wr::http2 {

enum class Role { client, server };

enum class StreamState { idle, open, half_closed_local, half_closed_remote, closed };
const char* state_name(StreamState s);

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
    // A complete header block (HPACK, C1.17) on a stream that takes it.
    std::function<void(uint32_t stream, const Bytes& block, bool end_stream)> on_headers;
    // A complete header block on a stream that does NOT take it (refused, reset,
    // closed). It must still be HPACK-decoded: the dynamic table moves on with
    // every block, used or not.
    std::function<void(uint32_t stream, const Bytes& block)> on_discarded_headers;
    std::function<void(uint32_t stream, const uint8_t* data, size_t size, bool end_stream)> on_data;
    std::function<void(const Settings& peer)> on_settings;   // the peer's settings, applied
    std::function<void()> on_settings_ack;                   // the peer took ours
    std::function<void(const std::array<uint8_t, 8>&)> on_ping_ack;
    std::function<void(uint32_t last_stream, Error error, const std::string& debug)> on_goaway;
    std::function<void(uint32_t stream, Error error)> on_rst_stream;  // the peer reset a stream
    std::function<void(const Frame& frame)> on_frame;        // every frame received, first (for tools)
  };

  // `local`: what we tell the peer. A client always says ENABLE_PUSH 0.
  Connection(Role role, Events events, Settings local = Settings());

  // The opening bytes: a client's preface, then our SETTINGS.
  void start();

  // Bytes from the peer, in order, any amount. False once the connection is
  // closed (a GOAWAY may be waiting in the output).
  bool receive(const uint8_t* data, size_t size);

  // What to send, in order; taking it empties the buffer.
  Bytes take_output();
  bool has_output() const { return !out_.empty(); }

  void ping(const std::array<uint8_t, 8>& data);
  void goaway(Error error, const std::string& debug = "");  // and close
  // A header block. On a stream we open (open_stream()) it starts the stream;
  // on the peer's it answers. Never held back by flow control.
  void send_headers(uint32_t stream, const Bytes& block, bool end_stream);
  // Body bytes: sent now as far as the windows allow, the rest queued and sent
  // when WINDOW_UPDATEs come. END_STREAM goes with the last byte.
  void send_data(uint32_t stream, const uint8_t* data, size_t size, bool end_stream);
  void send_rst_stream(uint32_t stream, Error error);      // a stream error of ours
  // The next stream we may open: odd for a client (1, 3, 5 ...), even for a server.
  uint32_t open_stream();

  bool closed() const { return closed_; }
  Error error() const { return error_; }           // why we closed (no_error after a clean goaway)
  const std::string& error_text() const { return error_text_; }
  const Settings& peer_settings() const { return peer_; }
  bool peer_settings_received() const { return peer_settings_received_; }
  bool settings_acked() const { return settings_acked_; }
  bool peer_going_away() const { return peer_goaway_; }

  StreamState stream_state(uint32_t stream) const;
  size_t buffered(uint32_t stream) const;          // body bytes waiting for window
  int64_t send_window(uint32_t stream) const;      // this stream's room (may be negative)
  int64_t connection_send_window() const { return conn_send_window_; }
  // Memory held for DATA waiting for window, over every stream it remembers (C1.24a: must not grow).
  size_t queued_capacity() const;

 private:
  struct Stream {
    StreamState state = StreamState::idle;
    int64_t send_window = 0, recv_window = 0;
    Bytes queued;            // DATA waiting for window
    bool queued_end = false; // ... and END_STREAM after it
    bool reset_by_us = false, reset_by_peer = false;
  };

  bool fail(Error error, const std::string& text);  // connection error
  bool stream_error(uint32_t stream, Error error);  // RST_STREAM; the connection goes on
  bool handle(const Frame& f);
  bool handle_settings(const Frame& f);
  bool handle_headers(const Frame& f);
  bool handle_data(const Frame& f);
  bool handle_window_update(const Frame& f);
  bool handle_rst_stream(const Frame& f);
  bool handle_priority(const Frame& f);
  bool peer_initiated(uint32_t stream) const { return (stream % 2 == 1) == (role_ == Role::server); }
  bool is_idle(uint32_t stream) const;
  Stream* find(uint32_t stream);
  void closed_by_peer_end(Stream& s);   // the peer sent END_STREAM
  void closed_by_our_end(Stream& s);    // we sent END_STREAM
  void flush_data();                    // send queued DATA while windows allow
  void forget_closed();                 // keep the map bounded

  Role role_;
  Events ev_;
  Settings local_, peer_;
  FrameReader reader_;
  Bytes out_;
  size_t preface_seen_ = 0;
  bool first_frame_ = true;
  bool peer_settings_received_ = false, settings_acked_ = false, peer_goaway_ = false;
  bool closed_ = false;
  Error error_ = Error::no_error;
  std::string error_text_;
  uint32_t next_stream_;
  uint32_t last_peer_stream_ = 0;     // highest stream the peer opened
  std::map<uint32_t, Stream> streams_;
  int64_t conn_send_window_ = kDefaultWindow, conn_recv_window_ = kDefaultWindow;
  // A header block in progress: only CONTINUATION on the same stream may follow.
  uint32_t block_stream_ = 0;
  bool block_end_stream_ = false;
  bool block_taken_ = true;           // false: the block goes to on_discarded_headers
  Bytes block_;
};

}  // namespace wr::http2
