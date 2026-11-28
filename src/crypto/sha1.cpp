#include "crypto/sha1.h"

#include <cstring>

namespace wr {

static inline uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

Sha1::Sha1() {
  // Initial state: fixed constants from the spec (RFC 3174 §6.1).
  h_[0] = 0x67452301;
  h_[1] = 0xEFCDAB89;
  h_[2] = 0x98BADCFE;
  h_[3] = 0x10325476;
  h_[4] = 0xC3D2E1F0;
}

void Sha1::update(const uint8_t* data, size_t len) {
  total_len_ += len;
  while (len > 0) {
    size_t take = kBlockSize - buf_len_;
    if (take > len) take = len;
    std::memcpy(buf_ + buf_len_, data, take);
    buf_len_ += take;
    data += take;
    len -= take;
    if (buf_len_ == kBlockSize) {  // a full block: mix it into the state
      process_block(buf_);
      buf_len_ = 0;
    }
  }
}

Sha1::Digest Sha1::finish() {
  // Padding (RFC 3174 §4):  [message][0x80][0x00 ...][64-bit length in bits]
  uint64_t bit_len = total_len_ * 8;

  uint8_t one = 0x80;
  update(&one, 1);
  uint8_t zero = 0;
  while (buf_len_ != 56) update(&zero, 1);  // leave exactly 8 bytes for the length

  uint8_t len_be[8];
  for (int i = 0; i < 8; i++) len_be[i] = uint8_t(bit_len >> (56 - 8 * i));
  update(len_be, 8);  // completes the final block

  Digest out;
  for (int i = 0; i < 5; i++) {  // state words, big-endian
    out[4 * i + 0] = uint8_t(h_[i] >> 24);
    out[4 * i + 1] = uint8_t(h_[i] >> 16);
    out[4 * i + 2] = uint8_t(h_[i] >> 8);
    out[4 * i + 3] = uint8_t(h_[i]);
  }
  return out;
}

void Sha1::process_block(const uint8_t* block) {
  // 1. Message schedule: expand 16 words into 80 (RFC 3174 §6.1 step b).
  uint32_t w[80];
  for (int i = 0; i < 16; i++)
    w[i] = uint32_t(block[4 * i]) << 24 | uint32_t(block[4 * i + 1]) << 16 |
           uint32_t(block[4 * i + 2]) << 8 | uint32_t(block[4 * i + 3]);
  for (int i = 16; i < 80; i++) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

  // 2. 80 rounds in 4 groups of 20, each with its own mixing function.
  uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4];
  for (int i = 0; i < 80; i++) {
    uint32_t f, k;
    if (i < 20) {
      f = (b & c) | (~b & d);  // "choose": b ? c : d, bit by bit
      k = 0x5A827999;
    } else if (i < 40) {
      f = b ^ c ^ d;  // parity
      k = 0x6ED9EBA1;
    } else if (i < 60) {
      f = (b & c) | (b & d) | (c & d);  // majority
      k = 0x8F1BBCDC;
    } else {
      f = b ^ c ^ d;  // parity
      k = 0xCA62C1D6;
    }
    uint32_t temp = rotl(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotl(b, 30);
    b = a;
    a = temp;
  }

  // 3. Add this block's result into the running state.
  h_[0] += a;
  h_[1] += b;
  h_[2] += c;
  h_[3] += d;
  h_[4] += e;
}

}  // namespace wr
