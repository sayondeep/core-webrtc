// video/pattern.h — a moving test picture, our first video source (Step 23).
//
//   +--------+--------+--------+--------+--------+--------+--------+--------+
//   | white  | yellow |  cyan  | green  |magenta |  red   |  blue  | black  |  colour bars:
//   |        |   [moving box]  |        |        |        |        |        |  is U/V right?
//   +--------+--------+--------+--------+--------+--------+--------+--------+
//   | grey ramp, black -> white            |   frame number  0042            |
//   +--------------------------------------+---------------------------------+
//
// Each part tests something you can SEE:
//   - the bars: eight known colours (100 % RGB). Wrong colours = wrong layout
//     or swapped U/V; a pale picture = full/limited range mixed up.
//   - the grey ramp: every brightness level; banding or clipped ends show
//     range or rounding mistakes. No colour at all: U = V = 128 exactly.
//   - the moving box (4 pixels per frame, bouncing): motion, for Step 25's
//     motion search; its edges show chroma subsampling (colour at half resolution).
//   - the frame number: dropped or repeated frames, and later end-to-end
//     latency (film the screen next to a clock).
// Built in RGB, then converted by rgb_to_i420() (video/layout.h).

#pragma once

#include "core/bytes.h"
#include "video/frame.h"

namespace wr::video {

// The RGB picture of frame number n (3 bytes per pixel).
Bytes test_pattern_rgb(int width, int height, int n);
// The same as a YUV 4:2:0 frame.
Frame test_pattern(int width, int height, int n);

}  // namespace wr::video
