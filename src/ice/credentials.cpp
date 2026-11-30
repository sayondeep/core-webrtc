#include "ice/credentials.h"

#include <cstdint>

#include "platform/platform.h"

namespace wr::ice {

// The characters RFC 8839 allows in ufrag and pwd: letters, digits, '+' and '/'.
// 64 of them, so 6 random bits pick one without bias.
static std::string random_ice_text(size_t length) {
  static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  uint8_t random[32];
  if (length > sizeof random) length = sizeof random;
  platform::fill_random(random, length);
  std::string out;
  for (size_t i = 0; i < length; i++) out += kAlphabet[random[i] & 0x3F];
  return out;
}

Credentials random_credentials() { return {random_ice_text(4), random_ice_text(24)}; }

}  // namespace wr::ice
