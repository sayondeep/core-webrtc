#include "video/color.h"

namespace wr::video {

namespace {
uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }
}  // namespace

Yuv rgb_to_yuv(Rgb c) {
  const int r = c.r, g = c.g, b = c.b;
  Yuv o;
  // ">> 8" of a negative number: arithmetic shift (rounds towards -infinity),
  // which is what the "+ 128" rounding term expects. Guaranteed since C++20.
  o.y = clamp8(((16829 * r + 33039 * g + 6416 * b + 32768) >> 16) + 16);
  o.u = clamp8(((-9714 * r - 19070 * g + 28784 * b + 32768) >> 16) + 128);
  o.v = clamp8(((28784 * r - 24103 * g - 4681 * b + 32768) >> 16) + 128);
  return o;
}

Rgb yuv_to_rgb(Yuv c) {
  // The inverse of BT.601 limited range, in 8.8 fixed point:
  //   R = 1.164 (Y - 16)                 + 1.596 (V - 128)
  //   G = 1.164 (Y - 16) - 0.392 (U-128) - 0.813 (V - 128)
  //   B = 1.164 (Y - 16) + 2.017 (U-128)
  const int y = c.y - 16, u = c.u - 128, v = c.v - 128;
  Rgb o;
  o.r = clamp8((298 * y + 409 * v + 128) >> 8);
  o.g = clamp8((298 * y - 100 * u - 208 * v + 128) >> 8);
  o.b = clamp8((298 * y + 516 * u + 128) >> 8);
  return o;
}

}  // namespace wr::video
