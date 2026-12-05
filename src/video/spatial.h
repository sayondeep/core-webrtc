// video/spatial.h — compress one frame with the 4x4 transform only (Step 24).
//
// Every 4x4 block of every plane goes the way it goes in an H.264 I-frame:
//
//   pixels - 128 --forward--> coefficients --quantise(QP)--> LEVELS  (what would be sent)
//                                                               |
//   pixels <--(+128, clamp)-- inverse <---- dequantise(QP) <----+     (what the decoder does)
//
// The encoder runs the decoder's half too: what matters is what the VIEWER
// will see, so quality is measured on the rebuilt picture, not the coefficients.
//
// SIMPLIFIED on purpose, compared with a real I-frame:
//   - no prediction: a real encoder first guesses each block from its already
//     decoded neighbours ("intra prediction") and transforms only the
//     DIFFERENCE. We subtract a flat 128 (as JPEG does), so a block's
//     average still costs a large DC level. Prediction: later.
//   - no entropy coding: the size is an ESTIMATE (below), not real bits (Step 26).
//   - every block is 4x4, chroma included (H.264 also has 16x16 luma blocks
//     with a second transform on the 16 DCs, and a 2x2 one for chroma DCs).
//
// PSNR, the standard "how close" number: 10 log10(255^2 / mean squared error),
// in dB. Identical pictures: infinite. ~40 dB and up: looks the same; ~30 dB:
// visible softness or blocks; ~25 dB and below: clearly damaged.
//
// SIZE ESTIMATE per block: 1 bit "has coefficients", then for each non-zero
// level in zigzag order the Exp-Golomb length of (zeros before it) and of the
// level itself (Step 26 builds the real code). Rough, but it moves exactly the
// way real sizes do: fewer and smaller non-zero levels = fewer bits.

#pragma once

#include <cstdint>

#include "core/bytes.h"
#include "video/frame.h"
#include "video/transform.h"

namespace wr::video {

struct PlaneStats {
  int blocks = 0;          // 4x4 blocks in the plane
  int coded_blocks = 0;    // blocks with at least one non-zero level
  int nonzero = 0;         // non-zero levels in the plane
  int64_t est_bits = 0;    // the size estimate above
  double psnr = 0;         // rebuilt vs original, dB (1e9 when identical)
};

struct SpatialResult {
  Frame rebuilt;
  PlaneStats y, u, v;
  int64_t est_bits() const { return y.est_bits + u.est_bits + v.est_bits; }
};

// The whole frame at one QP (chroma at chroma_qp(qp)).
SpatialResult code_spatial(const Frame& in, int qp);

// One block, every stage kept — for printing and tests. (x, y): its top-left
// pixel in the Y plane, multiples of 4.
struct BlockTrace {
  Block4 pixels, coefficients, levels, rebuilt;
  int est_bits = 0;
};
BlockTrace trace_block(const Frame& in, int x, int y, int qp);

double psnr(const Bytes& a, const Bytes& b);
int estimate_block_bits(const Block4& levels);
int exp_golomb_bits(uint32_t k);  // length of ue(k): 2 * floor(log2(k + 1)) + 1

}  // namespace wr::video
