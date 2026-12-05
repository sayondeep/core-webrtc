#include "video/transform.h"

#include <cstdlib>

namespace wr::video {

namespace {

// Which of the three scaling classes a position is in: both coordinates even
// (a), both odd (b), mixed (c). They differ because Cf's rows have lengths
// 2 and sqrt(10).
int position_class(int pos) {
  int r = pos / 4, c = pos % 4;
  if (r % 2 == 0 && c % 2 == 0) return 0;
  if (r % 2 == 1 && c % 2 == 1) return 1;
  return 2;
}

// Encoder: MF = 2^15 * PF / Qstep for QP 0..5 (then shifted by QP/6).
const int kMF[6][3] = {{13107, 5243, 8066}, {11916, 4660, 7490}, {10082, 4194, 6554},
                       {9362, 3647, 5825},  {8192, 3355, 5243},  {7282, 2893, 4559}};
// Decoder: V = Qstep * PF * 64 for QP 0..5 — H.264's normAdjust4x4 (§8.5.9),
// whose flat scaling list (16) has been divided out.
const int kV[6][3] = {{10, 16, 13}, {11, 18, 14}, {13, 20, 16}, {14, 23, 18}, {16, 25, 20}, {18, 29, 23}};

}  // namespace

const std::array<int, 16> kZigzag4x4 = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};

Block4 forward_transform(const Block4& x) {
  Block4 t{}, w{};
  // Rows: each row [x0 x1 x2 x3] times Cf^T, as butterflies.
  for (int r = 0; r < 4; r++) {
    const int* p = &x[size_t(r * 4)];
    int s03 = p[0] + p[3], d03 = p[0] - p[3], s12 = p[1] + p[2], d12 = p[1] - p[2];
    t[size_t(r * 4 + 0)] = s03 + s12;      // 1  1  1  1
    t[size_t(r * 4 + 1)] = 2 * d03 + d12;  // 2  1 -1 -2
    t[size_t(r * 4 + 2)] = s03 - s12;      // 1 -1 -1  1
    t[size_t(r * 4 + 3)] = d03 - 2 * d12;  // 1 -2  2 -1
  }
  // Columns: the same on each column.
  for (int c = 0; c < 4; c++) {
    int p0 = t[size_t(c)], p1 = t[size_t(4 + c)], p2 = t[size_t(8 + c)], p3 = t[size_t(12 + c)];
    int s03 = p0 + p3, d03 = p0 - p3, s12 = p1 + p2, d12 = p1 - p2;
    w[size_t(c)] = s03 + s12;
    w[size_t(4 + c)] = 2 * d03 + d12;
    w[size_t(8 + c)] = s03 - s12;
    w[size_t(12 + c)] = d03 - 2 * d12;
  }
  return w;
}

Block4 inverse_transform(const Block4& d) {
  // H.264 §8.5.12.2, literally: rows first, then columns, then (h + 32) >> 6.
  Block4 f{}, out{};
  for (int r = 0; r < 4; r++) {
    const int* p = &d[size_t(r * 4)];
    int e = p[0] + p[2], ff = p[0] - p[2], g = (p[1] >> 1) - p[3], h = p[1] + (p[3] >> 1);
    f[size_t(r * 4 + 0)] = e + h;
    f[size_t(r * 4 + 1)] = ff + g;
    f[size_t(r * 4 + 2)] = ff - g;
    f[size_t(r * 4 + 3)] = e - h;
  }
  for (int c = 0; c < 4; c++) {
    int p0 = f[size_t(c)], p1 = f[size_t(4 + c)], p2 = f[size_t(8 + c)], p3 = f[size_t(12 + c)];
    int e = p0 + p2, ff = p0 - p2, g = (p1 >> 1) - p3, h = p1 + (p3 >> 1);
    out[size_t(c)] = (e + h + 32) >> 6;
    out[size_t(4 + c)] = (ff + g + 32) >> 6;
    out[size_t(8 + c)] = (ff - g + 32) >> 6;
    out[size_t(12 + c)] = (e - h + 32) >> 6;
  }
  return out;
}

Block4 quantise(const Block4& w, int qp) {
  const int qbits = 15 + qp / 6;
  const int64_t f = (int64_t(1) << qbits) / 3;  // intra rounding offset
  Block4 level{};
  for (int i = 0; i < 16; i++) {
    int64_t mag = (int64_t(std::abs(w[size_t(i)])) * kMF[qp % 6][position_class(i)] + f) >> qbits;
    level[size_t(i)] = w[size_t(i)] < 0 ? -int(mag) : int(mag);
  }
  return level;
}

Block4 dequantise(const Block4& level, int qp) {
  Block4 w{};
  // "* (1 << n)", not "<< n": shifting a negative number left is only defined
  // since C++20, and sanitizers still flag it. Same result, no doubt.
  for (int i = 0; i < 16; i++) w[size_t(i)] = level[size_t(i)] * kV[qp % 6][position_class(i)] * (1 << (qp / 6));
  return w;
}

int chroma_qp(int qp) {
  static const int kTable[22] = {29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39};
  if (qp < 30) return qp < 0 ? 0 : qp;
  if (qp > kMaxQp) qp = kMaxQp;
  return kTable[qp - 30];
}

}  // namespace wr::video
