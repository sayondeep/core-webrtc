#include "video/spatial.h"

#include <cmath>

namespace wr::video {

int exp_golomb_bits(uint32_t k) {
  int n = 0;
  for (uint64_t v = uint64_t(k) + 1; v > 1; v >>= 1) n++;  // floor(log2(k + 1))
  return 2 * n + 1;
}

int estimate_block_bits(const Block4& levels) {
  int bits = 1;  // "this block has coefficients" (or not)
  int run = 0;
  bool any = false;
  for (int i = 0; i < 16; i++) {
    int v = levels[size_t(kZigzag4x4[size_t(i)])];
    if (v == 0) {
      run++;
      continue;
    }
    uint32_t mapped = v > 0 ? uint32_t(2 * v - 1) : uint32_t(-2 * v);  // se(v) -> ue
    bits += exp_golomb_bits(uint32_t(run)) + exp_golomb_bits(mapped);
    run = 0;
    any = true;
  }
  return any ? bits : 1;
}

double psnr(const Bytes& a, const Bytes& b) {
  if (a.size() != b.size() || a.empty()) return 0;
  double se = 0;
  for (size_t i = 0; i < a.size(); i++) {
    double d = double(a[i]) - double(b[i]);
    se += d * d;
  }
  if (se == 0) return 1e9;
  double mse = se / double(a.size());
  return 10.0 * std::log10(255.0 * 255.0 / mse);
}

namespace {

uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

// One block through encoder and decoder. Edge blocks of odd-sized planes
// repeat the last row / column.
BlockTrace code_block(const Bytes& plane, int w, int h, int bx, int by, int qp) {
  BlockTrace t;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++) {
      int x = bx + c < w ? bx + c : w - 1, y = by + r < h ? by + r : h - 1;
      t.pixels[size_t(r * 4 + c)] = plane[size_t(y) * size_t(w) + size_t(x)];
    }
  Block4 residual;
  for (int i = 0; i < 16; i++) residual[size_t(i)] = t.pixels[size_t(i)] - 128;
  t.coefficients = forward_transform(residual);
  t.levels = quantise(t.coefficients, qp);
  Block4 back = inverse_transform(dequantise(t.levels, qp));
  for (int i = 0; i < 16; i++) t.rebuilt[size_t(i)] = clamp8(back[size_t(i)] + 128);
  t.est_bits = estimate_block_bits(t.levels);
  return t;
}

PlaneStats code_plane(const Bytes& in, Bytes& out, int w, int h, int qp) {
  PlaneStats s;
  out.assign(in.size(), 0);
  for (int by = 0; by < h; by += 4)
    for (int bx = 0; bx < w; bx += 4) {
      BlockTrace t = code_block(in, w, h, bx, by, qp);
      s.blocks++;
      int nz = 0;
      for (int v : t.levels) nz += v != 0;
      s.nonzero += nz;
      s.coded_blocks += nz > 0;
      s.est_bits += t.est_bits;
      for (int r = 0; r < 4 && by + r < h; r++)
        for (int c = 0; c < 4 && bx + c < w; c++)
          out[size_t(by + r) * size_t(w) + size_t(bx + c)] = uint8_t(t.rebuilt[size_t(r * 4 + c)]);
    }
  s.psnr = psnr(in, out);
  return s;
}

}  // namespace

SpatialResult code_spatial(const Frame& in, int qp) {
  SpatialResult r;
  r.rebuilt = Frame::make(in.width, in.height);
  r.y = code_plane(in.y, r.rebuilt.y, in.width, in.height, qp);
  int qpc = chroma_qp(qp);
  r.u = code_plane(in.u, r.rebuilt.u, in.cw(), in.ch(), qpc);
  r.v = code_plane(in.v, r.rebuilt.v, in.cw(), in.ch(), qpc);
  return r;
}

BlockTrace trace_block(const Frame& in, int x, int y, int qp) { return code_block(in.y, in.width, in.height, x, y, qp); }

}  // namespace wr::video
