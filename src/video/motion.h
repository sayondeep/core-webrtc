// video/motion.h — temporal compression: motion search, P-frames, a GOP (Step 25).
//
// Step 24 squeezed ONE picture. But frame 2 of a video is nearly frame 1 again:
// the background stands still, things that move are the same things a few
// pixels further on. So instead of sending frame 2, send HOW TO MAKE IT FROM
// FRAME 1:
//
//   for each 16x16 MACROBLOCK of the new frame:
//     search the previous frame for the 16x16 area that looks most like it
//     MOTION VECTOR (dx, dy) = where that area is, relative to the block
//     PREDICTION = that area                       (the decoder can copy it too)
//     RESIDUAL   = block - prediction              (small, mostly 0)
//     send: the vector + the residual through Step 24's transform and quantiser
//
// THE RULE THAT MATTERS MOST: predict from what the DECODER has, not from the
// original. The decoder never sees the original frame 1; it sees frame 1 as
// rebuilt from quantised levels, with errors. If the encoder predicted from the
// original, its residual would correct for a picture the decoder doesn't have,
// and the two would drift apart, a little more every frame. So every encoder
// contains a decoder: encode_frame() builds its reference with decode_frame(),
// the same function a receiver runs. (The lab's --drift shows what goes wrong
// otherwise.)
//
// FRAME TYPES
//   I  (intra)  coded alone, as in Step 24. A decoder can start here.
//   P  (predicted) from the previous decoded frame. Useless without it.
//   B  (bi-predicted) from an earlier AND a later frame: needs the frames sent
//      out of order, which costs latency. WebRTC sends no B-frames; nor do we.
//   IDR: an I-frame that also tells the decoder "forget everything before me":
//      no later frame may refer back past it. The only place to join a stream
//      or recover from a loss. In WebRTC: what a PLI (Picture Loss Indication)
//      asks the sender for.
//   GOP (group of pictures): an I-frame and the P-frames up to the next one.
//      "GOP 30" at 30 frames/s = one keyframe per second.
//
// WHY ONE LOST PACKET HURTS SO LONG: a macroblock lost in frame n is wrong in
// frame n; frame n+1 copies from that wrong area (moved by its vectors); and so
// on. The error stays, and travels with the motion, until the next IDR. Hence
// NACK (resend the packet, fast) and PLI (send a keyframe, slow and big).
//
// SIMPLIFIED on purpose, compared with H.264 (each noted where it matters):
//   - one 16x16 vector per macroblock, whole pixels. H.264 also splits a
//     macroblock into 16x8, 8x16, 8x8 ... 4x4 parts, and uses quarter-pixel
//     vectors (interpolated positions), and up to 16 reference frames.
//   - no intra prediction, and no intra macroblocks inside P-frames (H.264 can
//     code a macroblock that matches nothing, e.g. revealed background, as intra).
//   - sizes are ESTIMATES (Exp-Golomb lengths, see video/spatial.h), not real bits.
//   - no deblocking filter.
// Like H.264: vectors may point outside the picture (the edge pixels repeat),
// a vector is sent as the difference from the median of its neighbours' vectors,
// and a "skipped" macroblock costs almost nothing.

#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "core/bytes.h"
#include "video/frame.h"
#include "video/transform.h"

namespace wr::video {

constexpr int kMbSize = 16;

// In luma pixels. prediction(x, y) = reference(x + dx, y + dy).
struct MotionVector {
  int dx = 0, dy = 0;
  bool operator==(const MotionVector& o) const { return dx == o.dx && dy == o.dy; }
  bool operator!=(const MotionVector& o) const { return !(*this == o); }
};

// Sum of absolute differences between the 16x16 block at (x, y) of `cur` and
// the block at (x + dx, y + dy) of `ref` (both planes w x h; pixels outside
// either picture repeat the nearest edge pixel). 0 = identical.
int sad16(const Bytes& cur, const Bytes& ref, int w, int h, int x, int y, MotionVector mv);

// FULL SEARCH: try every vector with |dx|, |dy| <= range, keep the lowest SAD.
// (0, 0) is tried first and only a strictly better vector replaces it, so a
// still or flat area keeps the zero vector. (2 * range + 1)^2 candidates: for
// range 16, 1089 per macroblock. Real encoders search cleverer (diamond,
// hexagon, starting from the neighbours' vectors); the P4's encoder in hardware.
struct SearchResult {
  MotionVector mv;
  int sad = 0;       // at mv
  int zero_sad = 0;  // at (0, 0): what NOT searching would cost
};
SearchResult full_search(const Bytes& cur, const Bytes& ref, int w, int h, int x, int y, int range);

// The vector a decoder expects, from the macroblocks left (a), above (b) and
// above-right (c): the median of each component. Only the difference from it
// is sent: neighbours usually move together, so the difference is mostly 0.
MotionVector median_predictor(MotionVector a, MotionVector b, MotionVector c);

// ---- What is sent ---------------------------------------------------------

enum class FrameType { I, P };
inline const char* frame_type_name(FrameType t) { return t == FrameType::I ? "I" : "P"; }

// One 16x16 macroblock: 16 luma + 4 + 4 chroma 4x4 blocks of quantised levels
// (raster order inside the macroblock), and for P-frames its vector.
struct Macroblock {
  bool inter = false;  // predicted from the reference (P), or from flat 128 (I)
  MotionVector mv;
  std::array<Block4, 16> y{};
  std::array<Block4, 4> u{}, v{};
  bool has_coefficients() const;
};

struct EncodedFrame {
  FrameType type = FrameType::I;
  int width = 0, height = 0, qp = 26;
  std::vector<Macroblock> mbs;  // raster order, ceil(w/16) x ceil(h/16)
  int mb_cols() const { return (width + kMbSize - 1) / kMbSize; }
  int mb_rows() const { return (height + kMbSize - 1) / kMbSize; }
};

// What a receiver does. `ref` = its previous decoded frame (unused for I).
Frame decode_frame(const EncodedFrame& f, const Frame* ref);

// The prediction alone, before the residual is added (the lab draws it).
Frame predict_frame(const EncodedFrame& f, const Frame* ref);

// A receiver that lost the packet with macroblock `index` HIDES the hole the
// usual way: it copies the same place from the previous frame ("concealment").
// Done here by rewriting the macroblock as a zero-vector one without residual.
void conceal_macroblock(EncodedFrame& f, int index);

// ---- The encoder ----------------------------------------------------------

struct FrameStats {
  int64_t header_bits = 0;    // per macroblock: skipped or not, its type
  int64_t mv_bits = 0;        // the vector differences
  int64_t residual_bits = 0;  // the levels (estimate, as in Step 24)
  int macroblocks = 0, skipped = 0;
  int64_t total_bits() const { return header_bits + mv_bits + residual_bits; }
};

struct EncodeResult {
  EncodedFrame coded;
  Frame prediction;  // for P: the motion-compensated guess
  Frame rebuilt;     // = decode_frame(coded, ref): what the decoder will have
  FrameStats stats;
  double psnr_y = 0;
};

// `ref` null -> an I-frame; otherwise a P-frame predicted from *ref, which
// must be the DECODER's frame (an earlier EncodeResult::rebuilt).
EncodeResult encode_frame(const Frame& cur, const Frame* ref, int qp, int search_range);

// The size estimate for a frame already coded (used by encode_frame).
FrameStats estimate_bits(const EncodedFrame& f);

}  // namespace wr::video
