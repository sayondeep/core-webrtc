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
// (A matching ByteReader for parsing arrives in Step 3.)

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wr {

using Bytes = std::vector<uint8_t>;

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

}  // namespace wr
