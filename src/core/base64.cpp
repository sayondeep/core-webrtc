#include "core/base64.h"

namespace wr {

static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode(const uint8_t* data, size_t len) {
  std::string out;
  out.reserve((len + 2) / 3 * 4);
  for (size_t i = 0; i < len; i += 3) {
    // Pack up to 3 bytes into a 24-bit group (missing bytes count as zero)...
    uint32_t group = uint32_t(data[i]) << 16;
    if (i + 1 < len) group |= uint32_t(data[i + 1]) << 8;
    if (i + 2 < len) group |= uint32_t(data[i + 2]);

    // ...and emit it as four 6-bit characters, padding with '='.
    out.push_back(kAlphabet[(group >> 18) & 0x3F]);
    out.push_back(kAlphabet[(group >> 12) & 0x3F]);
    out.push_back(i + 1 < len ? kAlphabet[(group >> 6) & 0x3F] : '=');
    out.push_back(i + 2 < len ? kAlphabet[group & 0x3F] : '=');
  }
  return out;
}

static int value_of(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

std::optional<Bytes> base64_decode(const std::string& text) {
  if (text.size() % 4 != 0) return std::nullopt;
  Bytes out;
  for (size_t i = 0; i < text.size(); i += 4) {
    int v[4];
    int pad = 0;
    for (int k = 0; k < 4; k++) {
      char c = text[i + k];
      if (c == '=') {
        // Padding is only legal in the last one or two positions of the last group.
        if (i + 4 != text.size() || k < 2) return std::nullopt;
        v[k] = 0;
        pad++;
      } else {
        if (pad) return std::nullopt;  // data after '='
        v[k] = value_of(c);
        if (v[k] < 0) return std::nullopt;
      }
    }
    uint32_t group = uint32_t(v[0]) << 18 | uint32_t(v[1]) << 12 | uint32_t(v[2]) << 6 | uint32_t(v[3]);
    out.push_back(uint8_t(group >> 16));
    if (pad < 2) out.push_back(uint8_t(group >> 8));
    if (pad < 1) out.push_back(uint8_t(group));
  }
  return out;
}

}  // namespace wr
