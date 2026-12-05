// video/transform.h — H.264's 4x4 integer transform and quantisation (Step 24).
//
// THE IDEA. 16 pixels of a 4x4 block are 16 numbers that look alike: neighbours
// are similar. A TRANSFORM rewrites them as 16 different numbers ("coefficients")
// that say the same thing in another way:
//
//     coefficient (0,0)  the block's average (DC)
//     (0,1) (0,2) (0,3)  how the block changes from left to right: slowly .. fast
//     (1,0) (2,0) (3,0)  ... from top to bottom
//     the rest           both at once (fine checkerboard-like detail)
//
// For a smooth block almost everything lands in DC and a few low-frequency
// coefficients; the others are near 0. Nothing is lost yet: the inverse gives
// the pixels back. QUANTISATION is what loses information: divide every
// coefficient by a step size and round, so the small ones become 0. Zeros cost
// almost nothing to send (Step 26). The step size is set by QP.
//
// THE FORWARD CORE TRANSFORM (H.264, Malvar et al. 2003): W = Cf X Cf^T with
//
//          | 1  1  1  1 |      rows: "average", "slope", "bend", "wiggle" —
//     Cf = | 2  1 -1 -2 |      an integer cousin of JPEG's DCT. Integers on
//          | 1 -1 -1  1 |      purpose: JPEG's floating-point DCT may decode
//          | 1 -2  2 -1 |      slightly differently on two machines; H.264's
//                              decodes to the SAME pixels everywhere, which
// matters because later frames are predicted from earlier decoded ones (Step 25)
// and a tiny mismatch would grow frame after frame ("drift").
//
// The rows of Cf are orthogonal but not of equal length (4, 10, 4, 10 when
// squared). The missing scaling is folded into the quantiser and the
// dequantiser below, so the transform itself needs only additions and shifts.
//
// QUANTISATION (encoder side, not fixed by the standard; the usual method):
//     level = sign(W) * ((|W| * MF + f) >> qbits),   qbits = 15 + QP/6
// MF depends on QP % 6 and on the coefficient's position (it carries the
// scaling). f = 2^qbits / 3: only a third of a step is added before cutting,
// so values round TOWARDS 0 (a "dead zone"): more coefficients become 0, which
// is cheap to send, at the price of errors up to 2/3 of a step instead of 1/2.
//
// DEQUANTISATION + INVERSE (decoder side, NORMATIVE: H.264 §8.5.12):
//     W' = level * V(QP % 6, position) << (QP / 6)
//     X' = (Ci W' Ci^T + 32) >> 6,  Ci with ±1 and ±1/2, done with shifts.
//
// QP 0..51. The step size doubles every 6: QP 30 quantises twice as coarsely as
// QP 24, four times as coarsely as QP 18.

#pragma once

#include <array>
#include <cstdint>

namespace wr::video {

using Block4 = std::array<int, 16>;  // row by row: [row * 4 + col]

constexpr int kMaxQp = 51;

// Pixels (or differences) -> coefficients, and back (with the decoder's rounding).
Block4 forward_transform(const Block4& x);
Block4 inverse_transform(const Block4& w);  // includes the final (x + 32) >> 6

// Coefficients -> quantised levels (what is sent), and levels -> coefficients.
Block4 quantise(const Block4& w, int qp);
Block4 dequantise(const Block4& level, int qp);

// The order in which a decoder reads the 16 levels: low frequencies first, so
// the zeros (mostly high frequencies) bunch up at the end. zigzag[i] = position.
extern const std::array<int, 16> kZigzag4x4;

// H.264 Table 8-15: chroma's QP for a luma QP (chroma is quantised more gently
// at high QP, because its errors show more as colour smears).
int chroma_qp(int qp);

}  // namespace wr::video
