// connection.cpp — Steps C1.16 and C1.18a: the rules of an HTTP/2 connection. See connection.h.

#include "http2/connection.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace wr::http2 {

namespace {

uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

constexpr size_t kKeepClosed = 128;  // closed streams remembered (how each closed matters, §5.1)

}  // namespace

const char* state_name(StreamState s) {
  static const char* names[] = {"idle", "open", "half-closed (local)", "half-closed (remote)", "closed"};
  return names[int(s)];
}

Connection::Connection(Role role, Events events, Settings local)
    : role_(role), ev_(std::move(events)), local_(local), reader_(local.max_frame_size),
      next_stream_(role == Role::client ? 1 : 2), conn_recv_window_(kDefaultWindow) {
  if (role_ == Role::client) local_.enable_push = false;  // we never want server push
}

void Connection::start() {
  if (role_ == Role::client) out_.insert(out_.end(), kPreface, kPreface + kPrefaceSize);
  std::vector<std::pair<uint16_t, uint32_t>> values;  // only what differs from the defaults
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

bool Connection::stream_error(uint32_t stream, Error error) {
  write_rst_stream(out_, stream, error);
  Stream& s = streams_[stream];
  s.state = StreamState::closed;
  s.reset_by_us = true;
  Bytes().swap(s.queued);  // released, not just emptied (see flush_data)
  forget_closed();
  return true;  // the connection goes on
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

bool Connection::is_idle(uint32_t stream) const {
  if (streams_.count(stream)) return streams_.at(stream).state == StreamState::idle;
  // Not known: idle if no stream that high was opened on its side yet; otherwise long closed.
  return peer_initiated(stream) ? stream > last_peer_stream_ : stream >= next_stream_;
}

Connection::Stream* Connection::find(uint32_t stream) {
  auto it = streams_.find(stream);
  return it == streams_.end() ? nullptr : &it->second;
}

StreamState Connection::stream_state(uint32_t stream) const {
  auto it = streams_.find(stream);
  if (it != streams_.end()) return it->second.state;
  return is_idle(stream) ? StreamState::idle : StreamState::closed;
}

size_t Connection::buffered(uint32_t stream) const {
  auto it = streams_.find(stream);
  return it == streams_.end() ? 0 : it->second.queued.size();
}

int64_t Connection::send_window(uint32_t stream) const {
  auto it = streams_.find(stream);
  return it == streams_.end() ? int64_t(peer_.initial_window_size) : it->second.send_window;
}

size_t Connection::queued_capacity() const {
  size_t n = 0;
  for (const auto& kv : streams_) n += kv.second.queued.capacity();
  return n;
}

void Connection::forget_closed() {
  // Keep the newest closed streams (how a stream closed decides how its late frames are
  // treated); older ones count as "closed long ago".
  size_t closed = 0;
  for (const auto& kv : streams_) closed += kv.second.state == StreamState::closed && kv.second.queued.empty();
  for (auto it = streams_.begin(); closed > kKeepClosed && it != streams_.end();) {
    if (it->second.state == StreamState::closed && it->second.queued.empty()) {
      it = streams_.erase(it);
      closed--;
    } else {
      ++it;
    }
  }
}

void Connection::closed_by_peer_end(Stream& s) {
  if (s.state == StreamState::open) s.state = StreamState::half_closed_remote;
  else if (s.state == StreamState::half_closed_local) s.state = StreamState::closed;
}

void Connection::closed_by_our_end(Stream& s) {
  if (s.state == StreamState::open) s.state = StreamState::half_closed_local;
  else if (s.state == StreamState::half_closed_remote) s.state = StreamState::closed;
}

uint32_t Connection::open_stream() {
  const uint32_t id = next_stream_;
  next_stream_ += 2;
  return id;
}

void Connection::send_headers(uint32_t stream, const Bytes& block, bool end_stream) {
  if (closed_) return;
  Stream& s = streams_[stream];
  if (s.state == StreamState::idle) {  // a stream we open now
    s.state = StreamState::open;
    s.send_window = peer_.initial_window_size;
    s.recv_window = local_.initial_window_size;
  }
  write_headers(out_, stream, block, end_stream, peer_.max_frame_size);
  if (end_stream) closed_by_our_end(s);
}

void Connection::send_data(uint32_t stream, const uint8_t* data, size_t size, bool end_stream) {
  if (closed_) return;
  Stream* s = find(stream);
  if (!s || s->state == StreamState::closed || s->state == StreamState::half_closed_local || s->queued_end) return;
  s->queued.insert(s->queued.end(), data, data + size);
  s->queued_end = end_stream;
  flush_data();
}

void Connection::send_rst_stream(uint32_t stream, Error error) {
  if (!closed_) stream_error(stream, error);
}

void Connection::flush_data() {
  // Round robin: each pass gives every waiting stream one frame's worth, so one big
  // upload cannot starve the others.
  for (bool progress = true; progress && !closed_;) {
    progress = false;
    for (auto& kv : streams_) {
      Stream& s = kv.second;
      if (s.state == StreamState::closed || s.state == StreamState::half_closed_local) continue;
      if (s.queued.empty()) {
        if (s.queued_end) {  // END_STREAM alone: an empty DATA frame needs no window
          write_data(out_, kv.first, nullptr, 0, true, peer_.max_frame_size);
          s.queued_end = false;
          closed_by_our_end(s);
          progress = true;
        }
        continue;
      }
      int64_t room = std::min<int64_t>(conn_send_window_, s.send_window);
      if (room <= 0) continue;
      const size_t n = size_t(std::min<int64_t>({room, int64_t(s.queued.size()), int64_t(peer_.max_frame_size)}));
      const bool last = n == s.queued.size() && s.queued_end;
      write_frame(out_, kData, last ? kEndStream : 0, kv.first, s.queued.data(), n);
      s.queued.erase(s.queued.begin(), s.queued.begin() + long(n));
      // Empty: give the memory back. erase() keeps the capacity, and a closed stream is
      // remembered (kKeepClosed) — 128 of them each holding a segment-sized buffer was the
      // C1.24a P4 crash (PSRAM drained at the video bitrate until an allocation aborted).
      if (s.queued.empty()) Bytes().swap(s.queued);
      s.send_window -= int64_t(n);
      conn_send_window_ -= int64_t(n);
      if (last) {
        s.queued_end = false;
        closed_by_our_end(s);
      }
      progress = true;
    }
  }
  forget_closed();
}

bool Connection::receive(const uint8_t* data, size_t size) {
  if (closed_) return false;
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
  if (first_frame_) {  // §3.4: the first frame each side sends is SETTINGS
    if (f.type != kSettings || f.has(kAck)) return fail(Error::protocol_error, "the first frame must be SETTINGS");
    first_frame_ = false;
  }
  if (block_stream_ && (f.type != kContinuation || f.stream != block_stream_))  // §6.10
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
          write_ping(out_, d, true);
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
      return handle_window_update(f);
    case kRstStream:
      return handle_rst_stream(f);
    case kHeaders:
    case kContinuation:
      return handle_headers(f);
    case kData:
      return handle_data(f);
    case kPriority:
      return handle_priority(f);
    case kPushPromise:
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
  for (size_t i = 0; i < n; i += 6) {  // in order: a value given twice, the last wins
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
  // §6.9.2: a new initial window shifts every stream's send window by the difference —
  // possibly below zero. The connection's window is not touched.
  const int64_t delta = int64_t(s.initial_window_size) - int64_t(peer_.initial_window_size);
  for (auto& kv : streams_) {
    kv.second.send_window += delta;
    if (kv.second.send_window > kLargestWindow) return fail(Error::flow_control_error, "a stream window above 2^31-1");
  }
  peer_ = s;
  peer_settings_received_ = true;
  write_settings_ack(out_);
  if (ev_.on_settings) ev_.on_settings(peer_);
  flush_data();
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
    size_t pad = 0;
    uint32_t depends_on = 0;
    if (f.has(kPadded)) {
      if (n < 1) return fail(Error::frame_size_error, "PADDED HEADERS without a pad length");
      pad = p[0];
      p++, n--;
    }
    if (f.has(kPriorityFlag)) {
      if (n < 5) return fail(Error::frame_size_error, "HEADERS with PRIORITY shorter than 5 bytes");
      depends_on = get32(p) & 0x7fffffff;
      p += 5, n -= 5;  // the deprecated priority scheme: read and ignored
    }
    if (pad > n) return fail(Error::protocol_error, "padding longer than the payload");
    block_.assign(p, p + (n - pad));
    block_stream_ = f.stream;
    block_end_stream_ = f.has(kEndStream);
    block_taken_ = true;

    // Which stream is this, and does it take the block?
    Stream* s = find(f.stream);
    const StreamState st = stream_state(f.stream);
    if (st == StreamState::idle) {
      if (!peer_initiated(f.stream)) return fail(Error::protocol_error, "HEADERS on a stream we never opened");
      if (role_ == Role::client) return fail(Error::protocol_error, "a server opened a stream (push is off)");
      if (f.stream <= last_peer_stream_) return fail(Error::protocol_error, "a client stream id that is not new");
      last_peer_stream_ = f.stream;
      Stream& ns = streams_[f.stream];
      ns.send_window = peer_.initial_window_size;
      ns.recv_window = local_.initial_window_size;
      size_t active = 0;
      for (const auto& kv : streams_)
        active += peer_initiated(kv.first) && kv.second.state != StreamState::closed && kv.second.state != StreamState::idle;
      if (depends_on == f.stream) {  // §5.3.1: a stream cannot depend on itself
        stream_error(f.stream, Error::protocol_error);
        block_taken_ = false;
      } else if (active >= local_.max_concurrent_streams) {  // §5.1.2: over our limit
        stream_error(f.stream, Error::refused_stream);
        block_taken_ = false;
      } else {
        ns.state = StreamState::open;
        if (block_end_stream_) closed_by_peer_end(ns);
      }
    } else if (st == StreamState::open || st == StreamState::half_closed_local) {
      // A response on our stream, or trailers (they must end the stream).
      if (role_ == Role::server && !block_end_stream_) {
        stream_error(f.stream, Error::protocol_error);  // a second header block that does not end the request
        block_taken_ = false;
      } else if (block_end_stream_) {
        closed_by_peer_end(*s);
      }
    } else if (st == StreamState::half_closed_remote) {
      stream_error(f.stream, Error::stream_closed);  // the peer had finished sending
      block_taken_ = false;
    } else {  // closed
      if (s && s->reset_by_us) {
        block_taken_ = false;  // frames in flight after our reset: ignored
      } else if (s && s->reset_by_peer) {
        stream_error(f.stream, Error::stream_closed);
        block_taken_ = false;
      } else {
        return fail(Error::stream_closed, "HEADERS on a closed stream");
      }
    }
  }
  if (!f.has(kEndHeaders)) return true;  // more CONTINUATION frames to come
  const uint32_t stream = block_stream_;
  block_stream_ = 0;
  Bytes block;
  block.swap(block_);
  if (block_taken_) {
    if (ev_.on_headers) ev_.on_headers(stream, block, block_end_stream_);
  } else if (ev_.on_discarded_headers) {
    ev_.on_discarded_headers(stream, block);
  }
  return true;
}

bool Connection::handle_data(const Frame& f) {
  if (f.stream == 0) return fail(Error::protocol_error, "DATA on stream 0");
  const StreamState st = stream_state(f.stream);
  if (st == StreamState::idle) return fail(Error::protocol_error, "DATA on an idle stream");
  const uint8_t* p = f.payload.data();
  size_t n = f.payload.size();
  size_t pad = 0;
  if (f.has(kPadded)) {
    if (n < 1) return fail(Error::frame_size_error, "PADDED DATA without a pad length");
    pad = p[0];
    p++, n--;
    if (pad > n) return fail(Error::protocol_error, "padding longer than the payload");
  }
  // Flow control counts the whole payload, padding included, on the connection — even for a
  // stream that will not take it.
  const int64_t size = int64_t(f.payload.size());
  if (size > conn_recv_window_) return fail(Error::flow_control_error, "more DATA than the connection window");
  if (size) {
    write_window_update(out_, 0, uint32_t(size));  // given back at once
  }
  Stream* s = find(f.stream);
  if (st == StreamState::half_closed_remote) return stream_error(f.stream, Error::stream_closed);
  if (st == StreamState::closed) {
    if (s && s->reset_by_us) return true;  // in flight after our reset: ignored
    if (s && s->reset_by_peer) return stream_error(f.stream, Error::stream_closed);
    return fail(Error::stream_closed, "DATA on a closed stream");
  }
  if (size > s->recv_window) return stream_error(f.stream, Error::flow_control_error);
  if (ev_.on_data) ev_.on_data(f.stream, p, n - pad, f.has(kEndStream));
  if (closed_) return false;
  s = find(f.stream);  // a callback may have reset it
  if (!s || s->state == StreamState::closed) return true;
  if (f.has(kEndStream)) closed_by_peer_end(*s);
  else if (size) write_window_update(out_, f.stream, uint32_t(size));
  return true;
}

bool Connection::handle_window_update(const Frame& f) {
  if (f.payload.size() != 4) return fail(Error::frame_size_error, "WINDOW_UPDATE must carry 4 bytes");
  const uint32_t inc = get32(f.payload.data()) & 0x7fffffff;
  if (f.stream == 0) {
    if (inc == 0) return fail(Error::protocol_error, "WINDOW_UPDATE of 0 on the connection");
    conn_send_window_ += inc;
    if (conn_send_window_ > kLargestWindow) return fail(Error::flow_control_error, "connection window above 2^31-1");
  } else {
    const StreamState st = stream_state(f.stream);
    if (st == StreamState::idle) return fail(Error::protocol_error, "WINDOW_UPDATE on an idle stream");
    Stream* s = find(f.stream);
    if (!s || st == StreamState::closed) return true;  // late, harmless
    if (inc == 0) return stream_error(f.stream, Error::protocol_error);
    s->send_window += inc;
    if (s->send_window > kLargestWindow) return stream_error(f.stream, Error::flow_control_error);
  }
  flush_data();
  return true;
}

bool Connection::handle_rst_stream(const Frame& f) {
  if (f.stream == 0) return fail(Error::protocol_error, "RST_STREAM on stream 0");
  if (f.payload.size() != 4) return fail(Error::frame_size_error, "RST_STREAM must carry 4 bytes");
  if (stream_state(f.stream) == StreamState::idle) return fail(Error::protocol_error, "RST_STREAM on an idle stream");
  Stream& s = streams_[f.stream];
  s.state = StreamState::closed;
  s.reset_by_peer = true;
  Bytes().swap(s.queued);  // released, not just emptied (see flush_data)
  s.queued_end = false;
  if (ev_.on_rst_stream) ev_.on_rst_stream(f.stream, Error(get32(f.payload.data())));
  forget_closed();
  return true;
}

bool Connection::handle_priority(const Frame& f) {
  if (f.stream == 0) return fail(Error::protocol_error, "PRIORITY on stream 0");
  if (f.payload.size() != 5) return stream_error(f.stream, Error::frame_size_error);
  if ((get32(f.payload.data()) & 0x7fffffff) == f.stream) return stream_error(f.stream, Error::protocol_error);
  return true;  // deprecated (RFC 9113 §5.3.2): read and ignored; it opens no stream
}

}  // namespace wr::http2
