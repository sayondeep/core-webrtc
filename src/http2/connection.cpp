// connection.cpp — Step C1.16: the rules of an HTTP/2 connection. See connection.h.

#include "http2/connection.h"

#include <cstring>
#include <vector>

namespace wr::http2 {

namespace {

uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

}  // namespace

Connection::Connection(Role role, Events events, Settings local)
    : role_(role), ev_(std::move(events)), local_(local), reader_(local.max_frame_size),
      next_stream_(role == Role::client ? 1 : 2) {
  if (role_ == Role::client) local_.enable_push = false;  // we never want server push
}

void Connection::start() {
  if (role_ == Role::client) out_.insert(out_.end(), kPreface, kPreface + kPrefaceSize);
  // Only what differs from the defaults needs saying.
  std::vector<std::pair<uint16_t, uint32_t>> values;
  const Settings d;
  if (local_.header_table_size != d.header_table_size) values.push_back({kHeaderTableSize, local_.header_table_size});
  if (local_.enable_push != d.enable_push) values.push_back({kEnablePush, local_.enable_push ? 1u : 0u});
  if (local_.max_concurrent_streams != d.max_concurrent_streams) values.push_back({kMaxConcurrentStreams, local_.max_concurrent_streams});
  if (local_.initial_window_size != d.initial_window_size) values.push_back({kInitialWindowSize, local_.initial_window_size});
  if (local_.max_frame_size != d.max_frame_size) values.push_back({kMaxFrameSize, local_.max_frame_size});
  if (local_.max_header_list_size != d.max_header_list_size) values.push_back({kMaxHeaderListSize, local_.max_header_list_size});
  write_settings(out_, values);
}

Bytes Connection::take_output() {
  Bytes o;
  o.swap(out_);
  return o;
}

bool Connection::fail(Error error, const std::string& text) {
  if (closed_) return false;
  write_goaway(out_, last_peer_stream_, error, text);
  closed_ = true;
  error_ = error;
  error_text_ = text;
  return false;
}

void Connection::goaway(Error error, const std::string& debug) {
  if (closed_) return;
  write_goaway(out_, last_peer_stream_, error, debug);
  closed_ = true;
  error_ = error;
  error_text_ = debug;
}

void Connection::ping(const std::array<uint8_t, 8>& data) {
  if (!closed_) write_ping(out_, data, false);
}

void Connection::send_headers(uint32_t stream, const Bytes& block, bool end_stream) {
  if (!closed_) write_headers(out_, stream, block, end_stream, peer_.max_frame_size);
}

void Connection::send_data(uint32_t stream, const uint8_t* data, size_t size, bool end_stream) {
  if (!closed_) write_data(out_, stream, data, size, end_stream, peer_.max_frame_size);
}

void Connection::send_rst_stream(uint32_t stream, Error error) {
  if (!closed_) write_rst_stream(out_, stream, error);
}

uint32_t Connection::open_stream() {
  const uint32_t id = next_stream_;
  next_stream_ += 2;
  return id;
}

bool Connection::receive(const uint8_t* data, size_t size) {
  if (closed_) return false;
  // A server first checks the client's preface, byte for byte (it may arrive in pieces).
  if (role_ == Role::server && preface_seen_ < kPrefaceSize) {
    const size_t n = std::min(size, kPrefaceSize - preface_seen_);
    if (std::memcmp(data, kPreface + preface_seen_, n) != 0)
      return fail(Error::protocol_error, "not the HTTP/2 connection preface");
    preface_seen_ += n;
    data += n;
    size -= n;
  }
  reader_.feed(data, size);
  Frame f;
  for (;;) {
    switch (reader_.next(f)) {
      case FrameReader::Result::need_more:
        return true;
      case FrameReader::Result::too_big:
        return fail(Error::frame_size_error, "a frame longer than our MAX_FRAME_SIZE");
      case FrameReader::Result::frame:
        if (ev_.on_frame) ev_.on_frame(f);
        if (!handle(f)) return false;
        if (closed_) return false;  // a callback closed it
    }
  }
}

bool Connection::handle(const Frame& f) {
  // §3.4: the first frame each side sends is SETTINGS.
  if (first_frame_) {
    if (f.type != kSettings || f.has(kAck)) return fail(Error::protocol_error, "the first frame must be SETTINGS");
    first_frame_ = false;
  }
  // §6.10: while a header block is open, only its CONTINUATION frames may come.
  if (block_stream_ && (f.type != kContinuation || f.stream != block_stream_))
    return fail(Error::protocol_error, "a header block was interrupted");

  const uint8_t* p = f.payload.data();
  const size_t n = f.payload.size();
  switch (f.type) {
    case kSettings:
      return handle_settings(f);
    case kPing:
      if (f.stream != 0) return fail(Error::protocol_error, "PING on a stream");
      if (n != 8) return fail(Error::frame_size_error, "PING must carry 8 bytes");
      {
        std::array<uint8_t, 8> d{};
        std::memcpy(d.data(), p, 8);
        if (f.has(kAck)) {
          if (ev_.on_ping_ack) ev_.on_ping_ack(d);
        } else {
          write_ping(out_, d, true);  // the same 8 bytes back
        }
      }
      return true;
    case kGoaway:
      if (f.stream != 0) return fail(Error::protocol_error, "GOAWAY on a stream");
      if (n < 8) return fail(Error::frame_size_error, "GOAWAY shorter than 8 bytes");
      peer_goaway_ = true;
      if (ev_.on_goaway) ev_.on_goaway(get32(p) & 0x7fffffff, Error(get32(p + 4)), std::string(p + 8, p + n));
      return true;
    case kWindowUpdate:
      if (n != 4) return fail(Error::frame_size_error, "WINDOW_UPDATE must carry 4 bytes");
      if ((get32(p) & 0x7fffffff) == 0) {
        if (f.stream == 0) return fail(Error::protocol_error, "WINDOW_UPDATE of 0 on the connection");
        write_rst_stream(out_, f.stream, Error::protocol_error);  // a stream error (§6.9)
      }
      return true;  // our sending stays below the default window until C1.18
    case kRstStream:
      if (f.stream == 0) return fail(Error::protocol_error, "RST_STREAM on stream 0");
      if (n != 4) return fail(Error::frame_size_error, "RST_STREAM must carry 4 bytes");
      if (ev_.on_rst_stream) ev_.on_rst_stream(f.stream, Error(get32(p)));
      return true;
    case kHeaders:
    case kContinuation:
      return handle_headers(f);
    case kData:
      return handle_data(f);
    case kPriority:
      if (f.stream == 0) return fail(Error::protocol_error, "PRIORITY on stream 0");
      if (n != 5) return fail(Error::frame_size_error, "PRIORITY must carry 5 bytes");
      return true;  // deprecated (RFC 9113 §5.3.2): read and ignored
    case kPushPromise:
      // We never allow push (a client says ENABLE_PUSH 0) — and a client never sends it.
      return fail(Error::protocol_error, "PUSH_PROMISE, though push is off");
    default:
      return true;  // §5.5: a frame type we do not know is ignored
  }
}

bool Connection::handle_settings(const Frame& f) {
  if (f.stream != 0) return fail(Error::protocol_error, "SETTINGS on a stream");
  const size_t n = f.payload.size();
  if (f.has(kAck)) {
    if (n != 0) return fail(Error::frame_size_error, "SETTINGS ACK with a payload");
    settings_acked_ = true;
    if (ev_.on_settings_ack) ev_.on_settings_ack();
    return true;
  }
  if (n % 6 != 0) return fail(Error::frame_size_error, "SETTINGS length not a multiple of 6");
  Settings s = peer_;
  for (size_t i = 0; i < n; i += 6) {
    const uint8_t* e = f.payload.data() + i;
    const uint16_t id = uint16_t(e[0] << 8 | e[1]);
    const uint32_t v = get32(e + 2);
    switch (id) {
      case kHeaderTableSize: s.header_table_size = v; break;
      case kEnablePush:
        if (v > 1) return fail(Error::protocol_error, "ENABLE_PUSH must be 0 or 1");
        if (v == 1 && role_ == Role::client) return fail(Error::protocol_error, "a server set ENABLE_PUSH to 1");
        s.enable_push = v == 1;
        break;
      case kMaxConcurrentStreams: s.max_concurrent_streams = v; break;
      case kInitialWindowSize:
        if (v > kLargestWindow) return fail(Error::flow_control_error, "INITIAL_WINDOW_SIZE above 2^31-1");
        s.initial_window_size = v;
        break;
      case kMaxFrameSize:
        if (v < kDefaultMaxFrameSize || v > kLargestMaxFrameSize) return fail(Error::protocol_error, "MAX_FRAME_SIZE outside 2^14 .. 2^24-1");
        s.max_frame_size = v;
        break;
      case kMaxHeaderListSize: s.max_header_list_size = v; break;
      default: break;  // §6.5.2: an unknown setting is ignored
    }
  }
  peer_ = s;
  peer_settings_received_ = true;
  write_settings_ack(out_);
  if (ev_.on_settings) ev_.on_settings(peer_);
  return true;
}

bool Connection::handle_headers(const Frame& f) {
  if (f.stream == 0) return fail(Error::protocol_error, std::string(type_name(f.type)) + " on stream 0");
  const uint8_t* p = f.payload.data();
  size_t n = f.payload.size();
  if (f.type == kContinuation) {
    if (!block_stream_) return fail(Error::protocol_error, "CONTINUATION without a header block");
    block_.insert(block_.end(), p, p + n);
  } else {
    // A new stream from the peer: a client opens odd ones, ever higher (§5.1.1).
    if (role_ == Role::server) {
      if (f.stream % 2 == 0 || f.stream <= last_peer_stream_) return fail(Error::protocol_error, "a client stream id that is even or not new");
      last_peer_stream_ = f.stream;
    }
    size_t pad = 0;
    if (f.has(kPadded)) {
      if (n < 1) return fail(Error::frame_size_error, "PADDED HEADERS without a pad length");
      pad = p[0];
      p++, n--;
    }
    if (f.has(kPriorityFlag)) {
      if (n < 5) return fail(Error::frame_size_error, "HEADERS with PRIORITY shorter than 5 bytes");
      p += 5, n -= 5;  // deprecated priority: skipped
    }
    if (pad > n) return fail(Error::protocol_error, "padding longer than the payload");
    block_.assign(p, p + (n - pad));
    block_stream_ = f.stream;
    block_end_stream_ = f.has(kEndStream);
  }
  if (!f.has(kEndHeaders)) return true;  // more CONTINUATION frames to come
  const uint32_t stream = block_stream_;
  block_stream_ = 0;
  Bytes block;
  block.swap(block_);
  if (ev_.on_headers) ev_.on_headers(stream, block, block_end_stream_);
  return true;
}

bool Connection::handle_data(const Frame& f) {
  if (f.stream == 0) return fail(Error::protocol_error, "DATA on stream 0");
  const uint8_t* p = f.payload.data();
  size_t n = f.payload.size();
  size_t pad = 0;
  if (f.has(kPadded)) {
    if (n < 1) return fail(Error::frame_size_error, "PADDED DATA without a pad length");
    pad = p[0];
    p++, n--;
    if (pad > n) return fail(Error::protocol_error, "padding longer than the payload");
  }
  if (ev_.on_data) ev_.on_data(f.stream, p, n - pad, f.has(kEndStream));
  // Flow control (§6.9) counts the whole payload, padding included. Give it back
  // at once: to the connection, and to the stream if more is coming on it.
  if (!f.payload.empty() && !closed_) {
    write_window_update(out_, 0, uint32_t(f.payload.size()));
    if (!f.has(kEndStream)) write_window_update(out_, f.stream, uint32_t(f.payload.size()));
  }
  return true;
}

}  // namespace wr::http2
