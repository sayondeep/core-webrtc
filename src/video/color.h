// video/color.h — RGB <-> YUV, by hand (Step 23).
//
// RGB says how much red, green and blue light. YUV (properly Y'CbCr) says the
// same colour as brightness + two colour differences:
//
//     Y = 0.299 R + 0.587 G + 0.114 B        how bright (green counts most:
//                                             the eye is most sensitive to it)
//     U = (B - Y) * 0.564                     how much bluer than grey
//     V = (R - Y) * 0.713                     how much redder than grey
//
// Grey (R = G = B) has U = V = 0: all its information is in Y. That is why the
// colour planes compress so well and can be stored at lower resolution.
//
// THE STANDARD: ITU-R BT.601 ("SD" colour, what H.264 assumes when the SPS
// says nothing else, and what browsers decode baseline WebRTC video as).
// "LIMITED" (or "TV", "MPEG") RANGE, as in practically all video:
//
//     Y   16 (black) .. 235 (white)
//     U,V 16 .. 240, with 128 = no colour
//
// The unused codes below 16 and above 235/240 are headroom from analogue TV
// (and keep codes 0 and 255 free for sync words in old interfaces). JPEG uses
// "full range" 0..255 instead — mixing the two is the classic "washed-out" or
// "crushed blacks" bug.
//
// INTEGER FORM. The standard's coefficients (Y = 16 + 65.481 R' + 128.553 G'
// + 24.966 B', R' = R/255, and likewise for Cb, Cr), times 65536/255, rounded:
//
//     Y = (( 16829 R + 33039 G +  6416 B + 32768) >> 16) + 16
//     U = (( -9714 R - 19070 G + 28784 B + 32768) >> 16) + 128
//     V = (( 28784 R - 24103 G -  4681 B + 32768) >> 16) + 128
//
// The U and V rows each sum to exactly 0, so grey gets exactly 128. The
// well-known 8-bit version (66, 129, 25 / -38, -74, 112 / 112, -94, -18, >> 8)
// rounds the coefficients to 1/256, and that alone puts Y one code off on
// four of the eight colour bars (cyan, green, magenta, red). With 1/65536 all
// eight match the standard exactly (test video_bt601_colour_bars).

#pragma once

#include <cstdint>

namespace wr::video {

struct Rgb {
  uint8_t r = 0, g = 0, b = 0;
};
struct Yuv {
  uint8_t y = 16, u = 128, v = 128;
};

Yuv rgb_to_yuv(Rgb c);
Rgb yuv_to_rgb(Yuv c);  // the inverse; values outside RGB's range are clamped

}  // namespace wr::video
