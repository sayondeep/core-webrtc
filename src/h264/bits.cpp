#include "h264/bits.h"

namespace wr::h264 {

// ---- BitReader --------------------------------------------------------------

int BitReader::bit() {
  if (pos_ >= size_ * 8) {
    fail("read past the end of the data");
    return -1;
  }
  // Most significant bit first: bit 0 of the stream is 0x80 of byte 0.
  int b = data_[pos_ / 8] >> (7 - pos_ % 8) & 1;
  pos_++;
  return b;
}

uint32_t BitReader::u(int n) {
  if (n < 0 || n > 32) {
    fail("u(n) with n outside 0..32");
    return 0;
  }
  if (size_t(n) > bits_left()) {
    pos_ = size_ * 8;  // everything is consumed; nothing sensible follows
    fail("read past the end of the data");
    return 0;
  }
  uint64_t v = 0;
  for (int i = 0; i < n; i++) v = v << 1 | uint64_t(bit());
  return uint32_t(v);
}

uint32_t BitReader::ue() {
  // 1. Count the zeros before the first 1.
  int zeros = 0;
  for (;;) {
    int b = bit();
    if (b < 0) return 0;
    if (b == 1) break;
    if (++zeros > 31) {
      // 32 zeros would mean a value of at least 2^32 - 1: no field in the
      // standard is that large (§9.1: codeNum fits 32 bits). Corrupt data.
      fail("Exp-Golomb code with more than 31 leading zeros");
      return 0;
    }
  }
  // 2. The 1 we just read plus `zeros` more bits form k + 1.
  uint64_t value = uint64_t(1) << zeros | u(zeros);
  return ok() ? uint32_t(value - 1) : 0;
}

int32_t BitReader::se() {
  uint32_t k = ue();
  // k odd -> positive (k + 1) / 2; k even -> negative k / 2 (Table 9-3).
  return k & 1 ? int32_t((uint64_t(k) + 1) / 2) : -int32_t(k / 2);
}

uint32_t BitReader::te(uint32_t max) {
  if (max > 1) return ue();
  return flag() ? 0 : 1;
}

void BitReader::skip(size_t bits) {
  if (bits > bits_left()) {
    pos_ = size_ * 8;
    fail("read past the end of the data");
    return;
  }
  pos_ += bits;
}

bool BitReader::more_rbsp_data() const {
  if (!ok()) return false;
  // Find the stop bit: the last 1 bit in the data. Trailing zero bytes after
  // it (cabac_zero_words, padding) are allowed and skipped.
  size_t last = size_;
  while (last > 0 && data_[last - 1] == 0) last--;
  if (last == 0) return false;
  uint8_t b = data_[last - 1];
  int lowest = 0;
  while (!(b >> lowest & 1)) lowest++;
  size_t stop_bit = (last - 1) * 8 + size_t(7 - lowest);
  return pos_ < stop_bit;
}

bool BitReader::rbsp_trailing_bits() {
  if (u(1) != 1) {
    fail("rbsp_stop_one_bit is not 1");
    return false;
  }
  while (!byte_aligned())
    if (u(1) != 0) {
      fail("rbsp_alignment_zero_bit is not 0");
      return false;
    }
  return ok();
}

// ---- BitWriter --------------------------------------------------------------

void BitWriter::bit(int b) {
  if (bits_ % 8 == 0) out_.push_back(0);
  if (b) out_.back() = uint8_t(out_.back() | 0x80 >> (bits_ % 8));
  bits_++;
}

void BitWriter::u(int n, uint32_t value) {
  if (n < 0 || n > 32) {
    if (!error_) error_ = "u(n) with n outside 0..32";
    return;
  }
  for (int i = n - 1; i >= 0; i--) bit(int(uint64_t(value) >> i & 1));
}

void BitWriter::ue(uint32_t k) {
  if (k == 0xFFFFFFFFu) {
    if (!error_) error_ = "ue(v) larger than 2^32 - 2";
    return;
  }
  // k + 1 has (zeros + 1) binary digits; write `zeros` 0s, then k + 1.
  uint64_t v = uint64_t(k) + 1;
  int zeros = 0;
  while (v >> (zeros + 1)) zeros++;
  u(zeros, 0);
  for (int i = zeros; i >= 0; i--) bit(int(v >> i & 1));
}

void BitWriter::se(int32_t v) {
  if (v == INT32_MIN) {
    if (!error_) error_ = "se(v) of -2^31 does not fit";
    return;
  }
  ue(v > 0 ? uint32_t(2 * int64_t(v) - 1) : uint32_t(-2 * int64_t(v)));
}

void BitWriter::te(uint32_t max, uint32_t k) {
  if (max > 1) return ue(k);
  flag(k == 0);  // inverted: 0 is written as 1
}

void BitWriter::rbsp_trailing_bits() {
  bit(1);
  while (!byte_aligned()) bit(0);
}

}  // namespace wr::h264
