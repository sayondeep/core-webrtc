// frame.cpp — Step C1.16: HTTP/2 frames. See frame.h.

#include "http2/frame.h"

#include <algorithm>

namespace wr::http2 {

namespace {

void put24(Bytes& out, uint32_t v) {
  out.push_back(uint8_t(v >> 16));
  out.push_back(uint8_t(v >> 8));
  out.push_back(uint8_t(v));
}
void put32(Bytes& out, uint32_t v) {
  out.push_back(uint8_t(v >> 24));
  out.push_back(uint8_t(v >> 16));
  out.push_back(uint8_t(v >> 8));
  out.push_back(uint8_t(v));
}
uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

std::string hex(const uint8_t* p, size_t n) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) s += {d[p[i] >> 4], d[p[i] & 15]};
  return s;
}

}  // namespace

const char* type_name(uint8_t type) {
  static const char* names[] = {"DATA",    "HEADERS", "PRIORITY", "RST_STREAM",    "SETTINGS",
                                "PUSH_PROMISE", "PING", "GOAWAY", "WINDOW_UPDATE", "CONTINUATION"};
  return type < 10 ? names[type] : "UNKNOWN";
}

const char* error_name(Error e) {
  static const char* names[] = {"NO_ERROR",          "PROTOCOL_ERROR",  "INTERNAL_ERROR",      "FLOW_CONTROL_ERROR",
                                "SETTINGS_TIMEOUT",  "STREAM_CLOSED",   "FRAME_SIZE_ERROR",    "REFUSED_STREAM",
                                "CANCEL",            "COMPRESSION_ERROR", "CONNECT_ERROR",     "ENHANCE_YOUR_CALM",
                                "INADEQUATE_SECURITY", "HTTP_1_1_REQUIRED"};
  return uint32_t(e) < 14 ? names[uint32_t(e)] : "UNKNOWN_ERROR";
}

const char* setting_name(uint16_t id) {
  static const char* names[] = {"?", "HEADER_TABLE_SIZE", "ENABLE_PUSH", "MAX_CONCURRENT_STREAMS",
                                "INITIAL_WINDOW_SIZE", "MAX_FRAME_SIZE", "MAX_HEADER_LIST_SIZE"};
  return id >= 1 && id <= 6 ? names[id] : "UNKNOWN_SETTING";
}

std::string describe(const Frame& f) {
  std::string s = std::string(type_name(f.type)) + " stream " + std::to_string(f.stream);
  const uint8_t* p = f.payload.data();
  const size_t n = f.payload.size();
  switch (f.type) {
    case kSettings:
      if (f.has(kAck)) return s + " ACK";
      for (size_t i = 0; i + 6 <= n; i += 6)
        s += std::string(" ") + setting_name(uint16_t(p[i] << 8 | p[i + 1])) + "=" + std::to_string(get32(p + i + 2));
      return s;
    case kPing:
      return s + (f.has(kAck) ? " ACK " : " ") + hex(p, n);
    case kGoaway:
      if (n < 8) return s + " (short)";
      return s + " last_stream=" + std::to_string(get32(p) & 0x7fffffff) + " " + error_name(Error(get32(p + 4))) +
             (n > 8 ? " \"" + std::string(p + 8, p + n) + "\"" : "");
    case kRstStream:
      return s + (n == 4 ? std::string(" ") + error_name(Error(get32(p))) : " (bad length)");
    case kWindowUpdate:
      return s + (n == 4 ? " +" + std::to_string(get32(p) & 0x7fffffff) : " (bad length)");
    case kData:
    case kHeaders:
    case kContinuation:
      s += " len " + std::to_string(n);
      if (f.type != kContinuation && f.has(kEndStream)) s += " END_STREAM";
      if (f.type != kData && f.has(kEndHeaders)) s += " END_HEADERS";
      if (f.has(kPadded)) s += " PADDED";
      if (f.type == kHeaders && f.has(kPriorityFlag)) s += " PRIORITY";
      if (f.type != kData) s += " [" + hex(p, std::min<size_t>(n, 48)) + (n > 48 ? "...]" : "]");
      return s;
    default:
      return s + " flags 0x" + hex(&f.flags, 1) + " len " + std::to_string(n);
  }
}

void write_frame(Bytes& out, uint8_t type, uint8_t flags, uint32_t stream, const uint8_t* payload, size_t size) {
  put24(out, uint32_t(size));
  out.push_back(type);
  out.push_back(flags);
  put32(out, stream & 0x7fffffff);  // the R bit is always 0
  if (size) out.insert(out.end(), payload, payload + size);
}

void write_settings(Bytes& out, const std::vector<std::pair<uint16_t, uint32_t>>& values) {
  Bytes p;
  for (const auto& v : values) {
    p.push_back(uint8_t(v.first >> 8));
    p.push_back(uint8_t(v.first));
    put32(p, v.second);
  }
  write_frame(out, kSettings, 0, 0, p.data(), p.size());
}

void write_settings_ack(Bytes& out) { write_frame(out, kSettings, kAck, 0, nullptr, 0); }

void write_ping(Bytes& out, const std::array<uint8_t, 8>& data, bool ack) {
  write_frame(out, kPing, ack ? kAck : 0, 0, data.data(), data.size());
}

void write_goaway(Bytes& out, uint32_t last_stream, Error error, const std::string& debug) {
  Bytes p;
  put32(p, last_stream & 0x7fffffff);
  put32(p, uint32_t(error));
  p.insert(p.end(), debug.begin(), debug.end());
  write_frame(out, kGoaway, 0, 0, p.data(), p.size());
}

void write_rst_stream(Bytes& out, uint32_t stream, Error error) {
  Bytes p;
  put32(p, uint32_t(error));
  write_frame(out, kRstStream, 0, stream, p.data(), p.size());
}

void write_window_update(Bytes& out, uint32_t stream, uint32_t increment) {
  Bytes p;
  put32(p, increment & 0x7fffffff);
  write_frame(out, kWindowUpdate, 0, stream, p.data(), p.size());
}

void write_headers(Bytes& out, uint32_t stream, const Bytes& block, bool end_stream, uint32_t max_frame_size) {
  // END_STREAM belongs to HEADERS even when CONTINUATION frames follow; END_HEADERS to the last frame.
  const size_t first = std::min<size_t>(block.size(), max_frame_size);
  const bool whole = first == block.size();
  write_frame(out, kHeaders, uint8_t((end_stream ? kEndStream : 0) | (whole ? kEndHeaders : 0)), stream, block.data(), first);
  for (size_t pos = first; pos < block.size();) {
    const size_t n = std::min<size_t>(block.size() - pos, max_frame_size);
    write_frame(out, kContinuation, pos + n == block.size() ? kEndHeaders : 0, stream, block.data() + pos, n);
    pos += n;
  }
}

void write_data(Bytes& out, uint32_t stream, const uint8_t* data, size_t size, bool end_stream, uint32_t max_frame_size) {
  size_t pos = 0;
  do {
    const size_t n = std::min<size_t>(size - pos, max_frame_size);
    write_frame(out, kData, end_stream && pos + n == size ? kEndStream : 0, stream, data + pos, n);
    pos += n;
  } while (pos < size);
}

void FrameReader::feed(const uint8_t* data, size_t size) {
  if (pos_ > 0 && pos_ == buf_.size()) {
    buf_.clear();
    pos_ = 0;
  } else if (pos_ > 65536) {  // drop what was read, now and then
    buf_.erase(buf_.begin(), buf_.begin() + long(pos_));
    pos_ = 0;
  }
  buf_.insert(buf_.end(), data, data + size);
}

FrameReader::Result FrameReader::next(Frame& out) {
  if (buffered() < kFrameHeaderSize) return Result::need_more;
  const uint8_t* h = buf_.data() + pos_;
  const uint32_t length = uint32_t(h[0]) << 16 | uint32_t(h[1]) << 8 | h[2];
  if (length > max_) return Result::too_big;
  if (buffered() < kFrameHeaderSize + length) return Result::need_more;
  out.type = h[3];
  out.flags = h[4];
  out.stream = get32(h + 5) & 0x7fffffff;  // the R bit is ignored on receipt
  out.payload.assign(h + kFrameHeaderSize, h + kFrameHeaderSize + length);
  pos_ += kFrameHeaderSize + length;
  return Result::frame;
}

}  // namespace wr::http2
