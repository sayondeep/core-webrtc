#include "video/motion.h"

#include <algorithm>
#include <cstdlib>

#include "video/spatial.h"

namespace wr::video {

namespace {

int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
uint8_t clamp8(int v) { return uint8_t(clampi(v, 0, 255)); }

// A sample of a w x h plane; outside the picture the nearest edge sample.
// This is what lets a vector point past the edge (H.264 does the same).
int at(const Bytes& p, int w, int h, int x, int y) {
  return p[size_t(clampi(y, 0, h - 1)) * size_t(w) + size_t(clampi(x, 0, w - 1))];
}

// The prediction of one sample.
//   luma: the reference sample the vector points at (whole pixels).
//   chroma: the chroma planes have half the resolution, so a vector of dx luma
//   pixels is dx/2 chroma samples. Odd dx lands BETWEEN two chroma samples: the
//   prediction is their rounded average (both halves for odd dx and dy). H.264
//   does the same with eighth-sample weights, because its vectors are quarter-pel.
int predict_sample(const Frame& ref, int plane, int x, int y, MotionVector mv) {
  if (plane == 0) return at(ref.y, ref.width, ref.height, x + mv.dx, y + mv.dy);
  const Bytes& p = plane == 1 ? ref.u : ref.v;
  const int w = ref.cw(), h = ref.ch();
  const int ix = x + (mv.dx >> 1), iy = y + (mv.dy >> 1);  // >> floors, also for negatives
  const int fx = mv.dx & 1, fy = mv.dy & 1;
  const int a = at(p, w, h, ix, iy), b = at(p, w, h, ix + fx, iy), c = at(p, w, h, ix, iy + fy),
            d = at(p, w, h, ix + fx, iy + fy);
  if (fx && fy) return (a + b + c + d + 2) >> 2;
  if (fx) return (a + b + 1) >> 1;
  if (fy) return (a + c + 1) >> 1;
  return a;
}

// Plane geometry of 4x4 block `k` of a macroblock: plane 0 has 16 blocks
// (a 4x4 grid of them), planes 1 and 2 have 4 (a 2x2 grid, 8x8 chroma samples).
void block_origin(int plane, int k, int mbx, int mby, int& bx, int& by) {
  if (plane == 0) {
    bx = mbx * 16 + (k % 4) * 4, by = mby * 16 + (k / 4) * 4;
  } else {
    bx = mbx * 8 + (k % 2) * 4, by = mby * 8 + (k / 2) * 4;
  }
}

Block4& levels_of(Macroblock& mb, int plane, int k) {
  return plane == 0 ? mb.y[size_t(k)] : plane == 1 ? mb.u[size_t(k)] : mb.v[size_t(k)];
}
const Block4& levels_of(const Macroblock& mb, int plane, int k) {
  return plane == 0 ? mb.y[size_t(k)] : plane == 1 ? mb.u[size_t(k)] : mb.v[size_t(k)];
}

// The 16 predicted samples of one 4x4 block. Positions past the right or
// bottom edge (a partial macroblock) use the edge position, as the source does.
Block4 predict_block(const Macroblock& mb, const Frame* ref, int plane, int bx, int by, int w, int h) {
  Block4 p;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++) {
      int x = std::min(bx + c, w - 1), y = std::min(by + r, h - 1);
      p[size_t(r * 4 + c)] = mb.inter && ref ? predict_sample(*ref, plane, x, y, mb.mv) : 128;
    }
  return p;
}

Bytes& plane_of(Frame& f, int plane) { return plane == 0 ? f.y : plane == 1 ? f.u : f.v; }
const Bytes& plane_of(const Frame& f, int plane) { return plane == 0 ? f.y : plane == 1 ? f.u : f.v; }

// prediction (+ residual if `add_residual`) -> out. Shared by the decoder and
// predict_frame(), so the encoder's picture of the decoder IS the decoder.
Frame reconstruct(const EncodedFrame& f, const Frame* ref, bool add_residual) {
  Frame out = Frame::make(f.width, f.height);
  const int qpc = chroma_qp(f.qp);
  for (int mby = 0; mby < f.mb_rows(); mby++)
    for (int mbx = 0; mbx < f.mb_cols(); mbx++) {
      const Macroblock& mb = f.mbs[size_t(mby * f.mb_cols() + mbx)];
      for (int plane = 0; plane < 3; plane++) {
        const int w = plane ? out.cw() : out.width, h = plane ? out.ch() : out.height;
        const int qp = plane ? qpc : f.qp;
        Bytes& dst = plane_of(out, plane);
        for (int k = 0; k < (plane ? 4 : 16); k++) {
          int bx, by;
          block_origin(plane, k, mbx, mby, bx, by);
          if (bx >= w || by >= h) continue;
          Block4 v = predict_block(mb, ref, plane, bx, by, w, h);
          if (add_residual) {
            Block4 res = inverse_transform(dequantise(levels_of(mb, plane, k), qp));
            for (int i = 0; i < 16; i++) v[size_t(i)] += res[size_t(i)];
          }
          for (int r = 0; r < 4 && by + r < h; r++)
            for (int c = 0; c < 4 && bx + c < w; c++)
              dst[size_t(by + r) * size_t(w) + size_t(bx + c)] = clamp8(v[size_t(r * 4 + c)]);
        }
      }
    }
  return out;
}

int median3(int a, int b, int c) { return std::max(std::min(a, b), std::min(std::max(a, b), c)); }

// se(v) as ue: 0, 1, -1, 2, -2 ... -> 0, 1, 2, 3, 4 ...
int se_bits(int v) { return exp_golomb_bits(v > 0 ? uint32_t(2 * v - 1) : uint32_t(-2 * v)); }

}  // namespace

bool Macroblock::has_coefficients() const {
  auto any = [](const Block4& b) { return std::any_of(b.begin(), b.end(), [](int v) { return v != 0; }); };
  return std::any_of(y.begin(), y.end(), any) || std::any_of(u.begin(), u.end(), any) ||
         std::any_of(v.begin(), v.end(), any);
}

namespace {

// SAD, but give up as soon as the sum reaches `limit` (that candidate has
// already lost). Most candidates lose within a few rows, so this alone makes
// the search several times faster. Blocks fully inside both pictures (almost
// all of them) skip the edge clamping.
int sad16_limited(const Bytes& cur, const Bytes& ref, int w, int h, int x, int y, MotionVector mv, int limit) {
  const int rx = x + mv.dx, ry = y + mv.dy;
  int sad = 0;
  if (x >= 0 && y >= 0 && x + kMbSize <= w && y + kMbSize <= h && rx >= 0 && ry >= 0 && rx + kMbSize <= w &&
      ry + kMbSize <= h) {
    for (int r = 0; r < kMbSize && sad < limit; r++) {
      const uint8_t* a = &cur[size_t(y + r) * size_t(w) + size_t(x)];
      const uint8_t* b = &ref[size_t(ry + r) * size_t(w) + size_t(rx)];
      for (int c = 0; c < kMbSize; c++) sad += std::abs(int(a[c]) - int(b[c]));
    }
    return sad;
  }
  for (int r = 0; r < kMbSize && sad < limit; r++)
    for (int c = 0; c < kMbSize; c++) sad += std::abs(at(cur, w, h, x + c, y + r) - at(ref, w, h, rx + c, ry + r));
  return sad;
}

}  // namespace

int sad16(const Bytes& cur, const Bytes& ref, int w, int h, int x, int y, MotionVector mv) {
  return sad16_limited(cur, ref, w, h, x, y, mv, 1 << 30);
}

SearchResult full_search(const Bytes& cur, const Bytes& ref, int w, int h, int x, int y, int range) {
  SearchResult best;
  best.sad = best.zero_sad = sad16(cur, ref, w, h, x, y, {0, 0});
  for (int dy = -range; dy <= range && best.sad > 0; dy++)
    for (int dx = -range; dx <= range; dx++) {
      if (dx == 0 && dy == 0) continue;
      int s = sad16_limited(cur, ref, w, h, x, y, {dx, dy}, best.sad);
      if (s < best.sad) best.sad = s, best.mv = {dx, dy};
    }
  return best;
}

MotionVector median_predictor(MotionVector a, MotionVector b, MotionVector c) {
  return {median3(a.dx, b.dx, c.dx), median3(a.dy, b.dy, c.dy)};
}

Frame decode_frame(const EncodedFrame& f, const Frame* ref) { return reconstruct(f, ref, true); }
Frame predict_frame(const EncodedFrame& f, const Frame* ref) { return reconstruct(f, ref, false); }

void conceal_macroblock(EncodedFrame& f, int index) {
  if (index < 0 || size_t(index) >= f.mbs.size()) return;
  Macroblock& mb = f.mbs[size_t(index)];
  mb = Macroblock{};
  mb.inter = f.type == FrameType::P;  // in an I-frame there is no "previous" to copy: grey
}

FrameStats estimate_bits(const EncodedFrame& f) {
  FrameStats s;
  const int cols = f.mb_cols();
  for (int i = 0; i < int(f.mbs.size()); i++) {
    const Macroblock& mb = f.mbs[size_t(i)];
    s.macroblocks++;
    int residual = 0;
    for (int plane = 0; plane < 3; plane++)
      for (int k = 0; k < (plane ? 4 : 16); k++) residual += estimate_block_bits(levels_of(mb, plane, k));
    if (f.type == FrameType::I) {
      s.header_bits += 1;  // its type
      s.residual_bits += residual;
      continue;
    }
    // The vector predictor from the neighbours already decoded (H.264 §8.4.1.3,
    // simplified): left A, above B, above-right C (above-left if C is outside).
    // A missing neighbour counts as (0, 0); on the top row only A exists, and
    // then A itself is the predictor.
    const int col = i % cols, row = i / cols;
    auto mv_at = [&](int c, int r) { return f.mbs[size_t(r * cols + c)].mv; };
    MotionVector a = col > 0 ? mv_at(col - 1, row) : MotionVector{};
    MotionVector pred = a;
    if (row > 0) {
      MotionVector b = mv_at(col, row - 1);
      MotionVector c = col + 1 < cols ? mv_at(col + 1, row - 1) : col > 0 ? mv_at(col - 1, row - 1) : MotionVector{};
      pred = median_predictor(a, b, c);
    }
    if (mb.mv == pred && !mb.has_coefficients()) {
      // SKIPPED: "same vector as the neighbours, nothing to add". H.264 sends
      // only a run length of skipped macroblocks; count it as one bit each.
      s.skipped++;
      s.header_bits += 1;
      continue;
    }
    s.header_bits += 2;  // "not skipped" + its type (roughly)
    // H.264 counts vectors in QUARTER pixels, so 1 whole pixel = 4.
    s.mv_bits += se_bits(4 * (mb.mv.dx - pred.dx)) + se_bits(4 * (mb.mv.dy - pred.dy));
    s.residual_bits += residual;
  }
  return s;
}

EncodeResult encode_frame(const Frame& cur, const Frame* ref, int qp, int search_range) {
  EncodeResult r;
  EncodedFrame& f = r.coded;
  f.type = ref ? FrameType::P : FrameType::I;
  f.width = cur.width, f.height = cur.height, f.qp = qp;
  f.mbs.resize(size_t(f.mb_cols()) * size_t(f.mb_rows()));
  const int qpc = chroma_qp(qp);

  for (int mby = 0; mby < f.mb_rows(); mby++)
    for (int mbx = 0; mbx < f.mb_cols(); mbx++) {
      Macroblock& mb = f.mbs[size_t(mby * f.mb_cols() + mbx)];
      if (ref) {
        // 1. Where in the reference does this block come from? (luma decides)
        mb.inter = true;
        mb.mv = full_search(cur.y, ref->y, cur.width, cur.height, mbx * 16, mby * 16, search_range).mv;
      }
      // 2. Residual = source - prediction, through Step 24's transform + quantiser.
      for (int plane = 0; plane < 3; plane++) {
        const int w = plane ? cur.cw() : cur.width, h = plane ? cur.ch() : cur.height;
        const Bytes& src = plane_of(cur, plane);
        for (int k = 0; k < (plane ? 4 : 16); k++) {
          int bx, by;
          block_origin(plane, k, mbx, mby, bx, by);
          if (bx >= w || by >= h) continue;
          Block4 pred = predict_block(mb, ref, plane, bx, by, w, h);
          Block4 res;
          for (int rr = 0; rr < 4; rr++)
            for (int c = 0; c < 4; c++) {
              int x = std::min(bx + c, w - 1), y = std::min(by + rr, h - 1);
              res[size_t(rr * 4 + c)] = src[size_t(y) * size_t(w) + size_t(x)] - pred[size_t(rr * 4 + c)];
            }
          levels_of(mb, plane, k) = quantise(forward_transform(res), plane ? qpc : qp);
        }
      }
    }

  // 3. Run the DECODER: its output, not `cur`, is the next frame's reference.
  r.rebuilt = decode_frame(f, ref);
  r.prediction = predict_frame(f, ref);
  r.stats = estimate_bits(f);
  r.psnr_y = psnr(cur.y, r.rebuilt.y);
  return r;
}

}  // namespace wr::video
