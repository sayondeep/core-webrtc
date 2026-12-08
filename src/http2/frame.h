// frame.h — Step C1.16: HTTP/2 frames (RFC 9113 §4, §6).
//
// HTTP/1.1 is text: a request line, header lines, an empty line, a body. HTTP/2
// carries the same meaning in binary FRAMES, so one TCP connection can carry
// many requests at once, interleaved. Every frame starts with the same 9 bytes:
//
//   +-----------------------------------------------+
//   |                 Length (24)                   |   payload bytes after these 9
//   +---------------+---------------+---------------+
//   |   Type (8)    |   Flags (8)   |
//   +-+-------------+---------------+-------------------------------+
//   |R|                 Stream Identifier (31)                      |   0 = the connection itself
//   +=+=============================================================+
//   |                   Frame Payload (Length bytes)                ...
//
// e.g.  00 00 06 | 04 | 00 | 00 00 00 00 | 00 03 00 00 00 64
//       length 6   SETTINGS   stream 0     MAX_CONCURRENT_STREAMS (3) = 100
//
// The types (§6): DATA 0 (body bytes), HEADERS 1 (a compressed header block,
// C1.17), PRIORITY 2 (deprecated), RST_STREAM 3 (cancel one stream), SETTINGS 4,
// PUSH_PROMISE 5 (server push; we turn it off), PING 6, GOAWAY 7, WINDOW_UPDATE 8
// (flow control, C1.18), CONTINUATION 9 (the rest of a header block too big for
// one frame). A type a receiver does not know it MUST ignore (§4.1, §5.5): that
// is how HTTP/2 grows without breaking old peers.
//
// Before any frame a client sends the 24-byte PREFACE "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n":
// an HTTP/1.1 server reads it as a nonsense request and fails at once, instead
// of misreading frames as text.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core/bytes.h"

namespace wr::http2 {

enum FrameType : uint8_t {
  kData = 0,
  kHeaders = 1,
  kPriority = 2,
  kRstStream = 3,
  kSettings = 4,
  kPushPromise = 5,
  kPing = 6,
  kGoaway = 7,
  kWindowUpdate = 8,
  kContinuation = 9,
};

// Flags; which ones a type knows is in §6 (the same bit means different things).
enum Flag : uint8_t {
  kEndStream = 0x01,   // DATA, HEADERS: the sender's last frame on this stream
  kAck = 0x01,         // SETTINGS, PING: an answer
  kEndHeaders = 0x04,  // HEADERS, CONTINUATION: the header block is complete
  kPadded = 0x08,      // DATA, HEADERS: a pad length byte first, padding last
  kPriorityFlag = 0x20,  // HEADERS: 5 bytes of (deprecated) priority first
};

// Error codes (§7), in RST_STREAM and GOAWAY.
enum class Error : uint32_t {
  no_error = 0x0,
  protocol_error = 0x1,
  internal_error = 0x2,
  flow_control_error = 0x3,
  settings_timeout = 0x4,
  stream_closed = 0x5,
  frame_size_error = 0x6,
  refused_stream = 0x7,
  cancel = 0x8,
  compression_error = 0x9,
  connect_error = 0xa,
  enhance_your_calm = 0xb,
  inadequate_security = 0xc,
  http_1_1_required = 0xd,
};

// SETTINGS parameters (§6.5.2).
enum SettingId : uint16_t {
  kHeaderTableSize = 1,      // HPACK dynamic table size (default 4096)
  kEnablePush = 2,           // server push allowed (default 1)
  kMaxConcurrentStreams = 3, // streams the sender lets the peer open (default unlimited)
  kInitialWindowSize = 4,    // a new stream's flow-control window (default 65535)
  kMaxFrameSize = 5,         // largest payload the sender accepts (default 16384)
  kMaxHeaderListSize = 6,    // advisory
};

constexpr char kPreface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
constexpr size_t kPrefaceSize = 24;
constexpr size_t kFrameHeaderSize = 9;
constexpr uint32_t kDefaultMaxFrameSize = 16384;       // 2^14: every peer must accept this
constexpr uint32_t kLargestMaxFrameSize = 16777215;    // 2^24 - 1
constexpr uint32_t kDefaultWindow = 65535;             // 2^16 - 1
constexpr uint32_t kLargestWindow = 2147483647;        // 2^31 - 1

const char* type_name(uint8_t type);  // "SETTINGS"; "UNKNOWN" for others
const char* error_name(Error e);      // "PROTOCOL_ERROR"
const char* setting_name(uint16_t id);

struct Frame {
  uint8_t type = 0;
  uint8_t flags = 0;
  uint32_t stream = 0;
  Bytes payload;
  bool has(uint8_t flag) const { return (flags & flag) != 0; }
};

// One line for humans, like `nghttp -v`: "SETTINGS stream 0 ACK", "DATA stream 1 len 12 END_STREAM".
std::string describe(const Frame& f);

// Writing. Every function appends one or more frames to `out`.
void write_frame(Bytes& out, uint8_t type, uint8_t flags, uint32_t stream, const uint8_t* payload, size_t size);
void write_settings(Bytes& out, const std::vector<std::pair<uint16_t, uint32_t>>& values);
void write_settings_ack(Bytes& out);
void write_ping(Bytes& out, const std::array<uint8_t, 8>& data, bool ack);
void write_goaway(Bytes& out, uint32_t last_stream, Error error, const std::string& debug = "");
void write_rst_stream(Bytes& out, uint32_t stream, Error error);
void write_window_update(Bytes& out, uint32_t stream, uint32_t increment);
// A header block: one HEADERS frame, and CONTINUATION frames when it is bigger than `max_frame_size`.
void write_headers(Bytes& out, uint32_t stream, const Bytes& block, bool end_stream,
                   uint32_t max_frame_size = kDefaultMaxFrameSize);
// Body bytes: as many DATA frames as `max_frame_size` needs; END_STREAM on the last.
void write_data(Bytes& out, uint32_t stream, const uint8_t* data, size_t size, bool end_stream,
                uint32_t max_frame_size = kDefaultMaxFrameSize);

// Cuts a byte stream into frames. TCP has no message boundaries: feed whatever
// recv() returned — a part of a frame, or several — then take frames with next().
class FrameReader {
 public:
  enum class Result { frame, need_more, too_big };

  explicit FrameReader(uint32_t max_frame_size = kDefaultMaxFrameSize) : max_(max_frame_size) {}
  void set_max_frame_size(uint32_t size) { max_ = size; }

  void feed(const uint8_t* data, size_t size);
  // frame: `out` holds the next frame. need_more: no whole frame yet. too_big:
  // the next frame is longer than the maximum (FRAME_SIZE_ERROR) — it is left unread.
  Result next(Frame& out);
  size_t buffered() const { return buf_.size() - pos_; }

 private:
  uint32_t max_;
  Bytes buf_;
  size_t pos_ = 0;
};

}  // namespace wr::http2
