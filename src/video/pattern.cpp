#include "video/pattern.h"

#include "video/layout.h"

namespace wr::video {

namespace {

struct Canvas {
  int w, h;
  Bytes px;
  void put(int x, int y, Rgb c) {
    if (x < 0 || y < 0 || x >= w || y >= h) return;
    uint8_t* p = &px[3 * (size_t(y) * size_t(w) + size_t(x))];
    p[0] = c.r, p[1] = c.g, p[2] = c.b;
  }
  void rect(int x0, int y0, int rw, int rh, Rgb c) {
    for (int y = y0; y < y0 + rh; y++)
      for (int x = x0; x < x0 + rw; x++) put(x, y, c);
  }
};

// Digits 0-9 as 3x5 dots, one row per 3 bits (top row first).
const uint16_t kFont[10] = {
    0b111101101101111, 0b010110010010111, 0b111001111100111, 0b111001111001111, 0b101101111001001,
    0b111100111001111, 0b111100111101111, 0b111001001001001, 0b111101111101111, 0b111101111001111,
};

void digit(Canvas& c, int x0, int y0, int scale, int d, Rgb colour) {
  for (int row = 0; row < 5; row++)
    for (int col = 0; col < 3; col++)
      if (kFont[d] >> (14 - (row * 3 + col)) & 1) c.rect(x0 + col * scale, y0 + row * scale, scale, scale, colour);
}

}  // namespace

Bytes test_pattern_rgb(int w, int h, int n) {
  Canvas c{w, h, Bytes(size_t(w) * size_t(h) * 3, 0)};
  const int bars_h = h * 2 / 3;

  // 1. Eight colour bars, 100 % RGB.
  const Rgb bars[8] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
                       {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {0, 0, 0}};
  for (int i = 0; i < 8; i++) {
    int x0 = w * i / 8, x1 = w * (i + 1) / 8;
    c.rect(x0, 0, x1 - x0, bars_h, bars[i]);
  }

  // 2. Bottom left: a grey ramp, black to white.
  const int half = w / 2;
  for (int x = 0; x < half; x++) {
    uint8_t g = uint8_t(half > 1 ? x * 255 / (half - 1) : 0);
    c.rect(x, bars_h, 1, h - bars_h, {g, g, g});
  }

  // 3. Bottom right: the frame number, four digits, white on dark grey.
  c.rect(half, bars_h, w - half, h - bars_h, {40, 40, 40});
  int scale = (h - bars_h) / 7;
  if (scale < 1) scale = 1;
  int value = n % 10000;
  for (int i = 0; i < 4; i++) {
    int d = value / (i == 0 ? 1000 : i == 1 ? 100 : i == 2 ? 10 : 1) % 10;
    digit(c, half + scale + i * 4 * scale, bars_h + scale, scale, d, {255, 255, 255});
  }

  // 4. The moving box: orange with a black border, 4 pixels per frame,
  //    bouncing between the left and right edges of the bars.
  int box = bars_h / 3;
  if (box < 4) box = 4;
  int travel = w - box;
  int x = travel > 0 ? (4 * n) % (2 * travel) : 0;
  if (x > travel) x = 2 * travel - x;
  int y = (bars_h - box) / 2;
  c.rect(x, y, box, box, {0, 0, 0});
  c.rect(x + 2, y + 2, box - 4, box - 4, {255, 128, 0});
  return c.px;
}

Frame test_pattern(int w, int h, int n) {
  Bytes rgb = test_pattern_rgb(w, h, n);
  return rgb_to_i420(rgb.data(), w, h);
}

}  // namespace wr::video
