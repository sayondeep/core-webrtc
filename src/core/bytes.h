// bytes.h — writing binary protocol data.
//
// Every protocol in WebRTC (STUN, TURN, RTP, RTCP, SRTP, DTLS, SCTP) is a binary
// format with fields packed back to back, in NETWORK BYTE ORDER = BIG-ENDIAN:
// the most significant byte goes on the wire first.
//
//   uint16_t 0x0001      -> wire bytes: 00 01
//   uint32_t 0x2112A442  -> wire bytes: 21 12 A4 42
//
// Your Mac (ARM64) and ESP32 are LITTLE-endian in memory, so we can't just
// memcpy an integer onto the wire. ByteWriter shifts each byte out explicitly,
// which is portable and makes the byte order visible in the code.
//
// ByteReader does the reverse: walks a received packet pulling fields out.

#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace wr {

using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------
// ByteReader: walks forward through a received packet.
//
// Network input is UNTRUSTED. A packet may claim "attribute length 500" while
// only 10 bytes remain — a classic buffer-overflow bug in C parsers. Every read
// here is bounds-checked and throws std::out_of_range instead of reading past
// the end.
// ---------------------------------------------------------------------------
class ByteReader {
 public:
  ByteReader(const uint8_t* data, size_t size) : p_(data), size_(size) {}

  size_t remaining() const { return size_ - pos_; }
  bool empty() const { return remaining() == 0; }

  uint8_t u8() {
    need(1);
    return p_[pos_++];
  }

  uint16_t u16() {
    need(2);
    uint16_t v = uint16_t(p_[pos_] << 8 | p_[pos_ + 1]);  // high byte first
    pos_ += 2;
    return v;
  }

  uint32_t u32() {
    need(4);
    uint32_t v = uint32_t(p_[pos_]) << 24 | uint32_t(p_[pos_ + 1]) << 16 |
                 uint32_t(p_[pos_ + 2]) << 8 | uint32_t(p_[pos_ + 3]);
    pos_ += 4;
    return v;
  }

  // Zero-copy: pointer to the next n bytes, then advance past them.
  const uint8_t* ptr(size_t n) {
    need(n);
    const uint8_t* q = p_ + pos_;
    pos_ += n;
    return q;
  }

  void skip(size_t n) { ptr(n); }

 private:
  void need(size_t n) const {
    if (remaining() < n) throw std::out_of_range("packet too short");
  }

  const uint8_t* p_;
  size_t size_;
  size_t pos_ = 0;
};

class ByteWriter {
 public:
  void u8(uint8_t v) { buf_.push_back(v); }

  void u16(uint16_t v) {
    buf_.push_back(uint8_t(v >> 8));  // high byte first
    buf_.push_back(uint8_t(v));
  }

  void u32(uint32_t v) {
    buf_.push_back(uint8_t(v >> 24));
    buf_.push_back(uint8_t(v >> 16));
    buf_.push_back(uint8_t(v >> 8));
    buf_.push_back(uint8_t(v));
  }

  void bytes(const uint8_t* d, size_t n) { buf_.insert(buf_.end(), d, d + n); }

  // Overwrite a field already written. Protocols often put a LENGTH in the
  // header that covers data written after it: write 0, write body, patch.
  void put_u16_at(size_t pos, uint16_t v) {
    buf_.at(pos) = uint8_t(v >> 8);
    buf_.at(pos + 1) = uint8_t(v);
  }

  size_t size() const { return buf_.size(); }
  const uint8_t* data() const { return buf_.data(); }
  const Bytes& buffer() const { return buf_; }

 private:
  Bytes buf_;
};

inline std::string to_hex(const uint8_t* d, size_t n) {
  static const char* digits = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) {
    s.push_back(digits[d[i] >> 4]);
    s.push_back(digits[d[i] & 0x0f]);
  }
  return s;
}

// "21 12 a4 42" or "2112a442" -> bytes. For tests and RFC test vectors.
// Returns an empty vector on malformed input.
inline Bytes from_hex(const std::string& hex) {
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  Bytes out;
  int hi = -1;
  for (char c : hex) {
    if (c == ' ' || c == '\n') continue;
    int v = nibble(c);
    if (v < 0) return {};
    if (hi < 0) {
      hi = v;
    } else {
      out.push_back(uint8_t(hi << 4 | v));
      hi = -1;
    }
  }
  return hi < 0 ? out : Bytes{};
}

}  // namespace wr
