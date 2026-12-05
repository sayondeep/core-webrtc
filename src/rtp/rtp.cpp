// rtp/rtp.cpp — see rtp.h. Step 30b.

#include "rtp/rtp.h"

namespace wr::rtp {

void write_header(const Header& h, uint8_t out[kHeaderLen]) {
  out[0] = 0x80;  // V=2, P=0, X=0, CC=0
  out[1] = uint8_t((h.marker ? 0x80 : 0) | (h.payload_type & 0x7f));
  out[2] = uint8_t(h.sequence >> 8);
  out[3] = uint8_t(h.sequence);
  out[4] = uint8_t(h.timestamp >> 24);
  out[5] = uint8_t(h.timestamp >> 16);
  out[6] = uint8_t(h.timestamp >> 8);
  out[7] = uint8_t(h.timestamp);
  out[8] = uint8_t(h.ssrc >> 24);
  out[9] = uint8_t(h.ssrc >> 16);
  out[10] = uint8_t(h.ssrc >> 8);
  out[11] = uint8_t(h.ssrc);
}

bool parse_header(const uint8_t* p, size_t len, Header& h, size_t& payload_offset, size_t& payload_len) {
  if (len < kHeaderLen || (p[0] >> 6) != 2) return false;
  const bool padding = p[0] & 0x20, extension = p[0] & 0x10;
  const size_t csrcs = p[0] & 0x0f;
  size_t off = kHeaderLen + 4 * csrcs;
  if (extension) {
    // 4 bytes: profile (16 bits) + length in 32-bit words (16 bits), then the words.
    if (off + 4 > len) return false;
    off += 4 + 4 * size_t(p[off + 2] << 8 | p[off + 3]);
  }
  if (off > len) return false;
  size_t end = len;
  if (padding) {
    // The last byte says how many padding bytes there are, itself included.
    size_t pad = p[len - 1];
    if (pad == 0 || pad > end - off) return false;
    end -= pad;
  }
  h.marker = p[1] & 0x80;
  h.payload_type = p[1] & 0x7f;
  h.sequence = uint16_t(p[2] << 8 | p[3]);
  h.timestamp = uint32_t(p[4]) << 24 | uint32_t(p[5]) << 16 | uint32_t(p[6]) << 8 | p[7];
  h.ssrc = uint32_t(p[8]) << 24 | uint32_t(p[9]) << 16 | uint32_t(p[10]) << 8 | p[11];
  payload_offset = off;
  payload_len = end - off;
  return true;
}

}  // namespace wr::rtp
