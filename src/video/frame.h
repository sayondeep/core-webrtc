// video/frame.h — one raw picture in memory, YUV 4:2:0 planar (Step 23).
//
// A camera sensor, an ISP, an encoder: everything in a video pipeline before
// compression passes pictures like this one around. Three PLANES:
//
//     Y  brightness ("luma"), one byte per pixel          width   x height
//     U  blue-difference colour ("chroma", Cb)             width/2 x height/2
//     V  red-difference colour  ("chroma", Cr)             width/2 x height/2
//
// 4:2:0 = for every 2x2 block of pixels: 4 Y samples, 1 U, 1 V. So the colour
// has a QUARTER of the resolution of the brightness. The eye hardly notices:
// it resolves brightness detail far better than colour detail. Bytes per
// pixel: (4 + 1 + 1) / 4 = 1.5, against 3 for RGB — half the data, before
// any compression at all.
//
//     1920 x 1080 x 1.5 bytes x 30 frames/s = 93 312 000 bytes/s = 746 Mbit/s
//
// That is what the camera's ISP hands the encoder. The stream we send is about
// 4 Mbit/s: the encoder has to throw away ~199 of every 200 bytes (Steps 24-29).
//
// This layout ("I420", ffmpeg's "yuv420p") is the one H.264 itself thinks in.
// Other layouts of the same samples: video/layout.h.
//
// Odd sizes: the chroma planes round UP ((w + 1) / 2), so the last column or
// row of pixels still has a colour sample. Video sizes are normally even.

#pragma once

#include <cstddef>
#include <cstdint>

#include "core/bytes.h"

namespace wr::video {

struct Frame {
  int width = 0, height = 0;
  Bytes y, u, v;

  static int chroma_width(int w) { return (w + 1) / 2; }
  static int chroma_height(int h) { return (h + 1) / 2; }
  // Bytes of one whole frame in a 4:2:0 layout (all three planes).
  static size_t size_420(int w, int h) {
    return size_t(w) * size_t(h) + 2 * size_t(chroma_width(w)) * size_t(chroma_height(h));
  }

  // An empty frame of this size (black: Y 16, U = V = 128, see video/color.h).
  static Frame make(int w, int h);

  int cw() const { return chroma_width(width); }
  int ch() const { return chroma_height(height); }
  uint8_t& Y(int x, int yy) { return y[size_t(yy) * size_t(width) + size_t(x)]; }
  uint8_t& U(int x, int yy) { return u[size_t(yy) * size_t(cw()) + size_t(x)]; }
  uint8_t& V(int x, int yy) { return v[size_t(yy) * size_t(cw()) + size_t(x)]; }
  uint8_t Y(int x, int yy) const { return y[size_t(yy) * size_t(width) + size_t(x)]; }
  uint8_t U(int x, int yy) const { return u[size_t(yy) * size_t(cw()) + size_t(x)]; }
  uint8_t V(int x, int yy) const { return v[size_t(yy) * size_t(cw()) + size_t(x)]; }
};

}  // namespace wr::video
