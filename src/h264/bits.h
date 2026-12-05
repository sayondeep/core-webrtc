// h264/bits.h — reading and writing H.264's bit-level syntax (Step 26).
//
// H.264 is not made of bytes. Its headers (SPS, PPS, slice headers) are a
// stream of BITS, and most numbers in it have no fixed width: small values
// get short codes. The standard writes every field with a "descriptor"
// (H.264 §7.2):
//
//   u(n)   unsigned, n bits, most significant bit first     profile_idc  u(8)
//   f(n)   n bits with a fixed value                        forbidden_zero_bit
//   ue(v)  unsigned Exp-Golomb, variable length             pic_width_in_mbs_minus1
//   se(v)  signed Exp-Golomb                                slice_qp_delta
//   te(v)  truncated Exp-Golomb (needs the value's range)   ref_idx_l0
//
// EXP-GOLOMB (§9.1). To write k: take k + 1 in binary (n + 1 digits), and put
// n zeros in front of it. To read: count the leading zeros (n), read n + 1
// bits, subtract 1.
//
//     k   k+1    code                  bits
//     0   1      1                     1
//     1   10     010                   3
//     2   11     011                   3
//     3   100    00100                 5
//     6   111    00111                 5
//     7   1000   0001000               7
//   255   1 0000 0000  0000000100000000   17     length = 2 floor(log2(k+1)) + 1
//
// No length field, no separator: the zeros say how many bits follow. Values
// near 0 (the common case: "QP change 0", "1 reference frame") cost 1-3 bits.
// The price: one wrong bit misreads everything after it.
//
// se(v) maps signed onto unsigned: k = 0 1 2 3 4 5 ... means 0 1 -1 2 -2 3 ...
// (positive first: k odd -> (k+1)/2, k even -> -k/2).
//
// What this reads is the RBSP ("raw byte sequence payload"): a NAL unit's
// bytes with the emulation-prevention bytes already removed (an encoder inserts
// 0x03 after any 00 00, so no start code 00 00 01 appears inside; Step 27
// removes them). An RBSP ends with rbsp_trailing_bits: one 1 bit, then 0 bits
// up to a byte boundary.
//
// NEVER TRUST THE INPUT: these bytes come from a network or a file. Reading
// past the end, or a code with 32 or more leading zeros, does not crash: it
// returns 0 and sets a STICKY error. Parse a whole header, then check ok() once.

#pragma once

#include <cstddef>
#include <cstdint>

#include "core/bytes.h"

namespace wr::h264 {

class BitReader {
 public:
  BitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
  explicit BitReader(const Bytes& b) : BitReader(b.data(), b.size()) {}

  uint32_t u(int n);    // u(n), n = 0..32
  bool flag() { return u(1) != 0; }
  uint32_t ue();        // 0 .. 2^32 - 2
  int32_t se();         // -(2^31 - 1) .. 2^31 - 1
  // te(v) with the value's range 0..max (§9.1.1): for max > 1 it is ue(v);
  // for max == 1 a single INVERTED bit (0 -> 1, 1 -> 0).
  uint32_t te(uint32_t max);
  void skip(size_t bits);

  bool byte_aligned() const { return pos_ % 8 == 0; }
  // True while there is syntax left before rbsp_trailing_bits (§7.2): i.e.
  // before the LAST 1 bit of the data (the stop bit).
  bool more_rbsp_data() const;
  // Reads rbsp_trailing_bits: a 1, then 0s to the byte boundary. False if
  // they are not there.
  bool rbsp_trailing_bits();

  size_t position() const { return pos_; }  // in bits from the start
  size_t bits_left() const { return size_ * 8 - pos_; }
  bool ok() const { return error_ == nullptr; }
  const char* error() const { return error_ ? error_ : ""; }

 private:
  int bit();  // one bit, or -1 at the end (sets the error)
  void fail(const char* why) {
    if (!error_) error_ = why;
  }
  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
  const char* error_ = nullptr;
};

class BitWriter {
 public:
  void u(int n, uint32_t value);  // the low n bits of value, n = 0..32
  void flag(bool b) { u(1, b ? 1 : 0); }
  void ue(uint32_t k);            // k <= 2^32 - 2 (larger: error)
  void se(int32_t v);             // |v| <= 2^31 - 1 (INT32_MIN: error)
  void te(uint32_t max, uint32_t k);
  void rbsp_trailing_bits();      // 1, then 0s to the byte boundary

  bool byte_aligned() const { return bits_ % 8 == 0; }
  size_t bit_count() const { return bits_; }
  // The bytes so far; an unfinished last byte is padded with 0 bits.
  const Bytes& bytes() const { return out_; }
  bool ok() const { return error_ == nullptr; }
  const char* error() const { return error_ ? error_ : ""; }

 private:
  void bit(int b);
  Bytes out_;
  size_t bits_ = 0;
  const char* error_ = nullptr;
};

}  // namespace wr::h264
