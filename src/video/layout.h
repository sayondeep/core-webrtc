// video/layout.h — the same 4:2:0 samples, in the orders real hardware wants (Step 23).
//
// A 4x2 picture has 8 Y, 2 U, 2 V samples. Where they sit in memory:
//
//   I420 / yuv420p   Y0 Y1 Y2 Y3 Y4 Y5 Y6 Y7 | U0 U1 | V0 V1        planar: three planes
//   YV12             Y0 .. Y7                | V0 V1 | U0 U1        same, U and V swapped
//   NV12             Y0 .. Y7                | U0 V0 U1 V1          "semi-planar": Y, then
//                                                                    U and V interleaved
//                                                                    (most camera ISPs, GPUs)
//   O_UYY_E_VYY      U0 Y0 Y1 U1 Y2 Y3                               line 1: U Y Y ...
//   (ESP32-P4        V0 Y4 Y5 V1 Y6 Y7                               line 2: V Y Y ...
//    H.264 encoder)
//
// O_UYY_E_VYY ("Odd line: U Y Y, Even line: V Y Y", lines counted from 1) is
// what the P4's hardware encoder reads and what its ISP can deliver
// (checked against ESP-IDF's examples/peripherals/h264/main/video_pattern.c).
// Each 2x2 block's U rides on its first line, V on its second; every line is
// 1.5 x width bytes, so the whole frame is the same size as I420. Packing the
// colour next to the pixels it belongs to lets the encoder read a picture in
// one pass, line by line, as the sensor delivers it.
//
// Same bytes, different order: a wrong layout does not crash anything — it
// shows as a picture with wrong colours (U and V swapped: reds turn blue), a
// green/pink tint (chroma read as luma), or diagonal stripes (wrong width).

#pragma once

#include <cstddef>
#include <cstdint>

#include "core/bytes.h"
#include "video/color.h"
#include "video/frame.h"

namespace wr::video {

// An RGB picture (3 bytes per pixel, R G B, rows top to bottom) -> I420. Y for
// every pixel; U and V from the AVERAGE colour of each 2x2 block — this is
// the chroma subsampling.
Frame rgb_to_i420(const uint8_t* rgb, int width, int height);
// I420 -> RGB, each pixel taking the U and V of its 2x2 block (for previews).
Bytes i420_to_rgb(const Frame& f);

// The whole frame as one buffer, in a layout.
Bytes to_i420_bytes(const Frame& f);  // Y | U | V
Bytes to_yv12_bytes(const Frame& f);  // Y | V | U   (the "swapped" mistake, on purpose)
Bytes to_nv12_bytes(const Frame& f);  // Y | U V U V ...
// Needs even width and height (the encoder's rule); empty otherwise.
Bytes to_o_uyy_e_vyy_bytes(const Frame& f);

// Back (false if the buffer has the wrong size).
bool from_i420_bytes(const uint8_t* p, size_t len, int width, int height, Frame& out);
bool from_nv12_bytes(const uint8_t* p, size_t len, int width, int height, Frame& out);
bool from_o_uyy_e_vyy_bytes(const uint8_t* p, size_t len, int width, int height, Frame& out);

}  // namespace wr::video
