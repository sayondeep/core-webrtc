#include "crypto/crc32.h"

#include <array>

namespace wr {

// The "reflected" form of the polynomial 0x04C11DB7. Reflected = bits processed
// least-significant first, which lets us shift right instead of left.
static constexpr uint32_t kPoly = 0xEDB88320;

// A 256-entry lookup table: the CRC contribution of every possible byte value.
// This turns the bit-by-bit algorithm (8 steps per byte) into 1 lookup per byte.
static std::array<uint32_t, 256> make_table() {
  std::array<uint32_t, 256> t{};
  for (uint32_t n = 0; n < 256; n++) {
    uint32_t c = n;
    for (int k = 0; k < 8; k++) c = (c & 1) ? (kPoly ^ (c >> 1)) : (c >> 1);
    t[n] = c;
  }
  return t;
}

uint32_t crc32(const uint8_t* data, size_t len) {
  static const std::array<uint32_t, 256> table = make_table();
  uint32_t crc = 0xFFFFFFFF;  // start with all ones
  for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFF;    // final inversion
}

}  // namespace wr
