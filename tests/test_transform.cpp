// Step 24 — H.264's 4x4 integer transform, quantisation, and one frame through both.
//
// Independent references: the transform's matrix definition (W = Cf X Cf^T,
// computed here by plain matrix multiplication, not by our butterflies); the
// published quantiser step sizes (Qstep 0.625 ... 1.125 for QP 0-5, doubling
// every 6) and post-scaling factors; the zigzag order and chroma QP table of
// the H.264 standard (Tables 8-13 and 8-15).

#include <cmath>
#include <cstdlib>
#include <set>

#include "test.h"
#include "video/pattern.h"
#include "video/spatial.h"
#include "video/transform.h"

using namespace wr;
using namespace wr::video;

namespace {

const int kCf[4][4] = {{1, 1, 1, 1}, {2, 1, -1, -2}, {1, -1, -1, 1}, {1, -2, 2, -1}};

Block4 matrix_forward(const Block4& x) {  // Cf X Cf^T, the definition
  int t[4][4] = {}, w[4][4] = {};
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++)
      for (int k = 0; k < 4; k++) t[i][j] += kCf[i][k] * x[size_t(k * 4 + j)];
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++)
      for (int k = 0; k < 4; k++) w[i][j] += t[i][k] * kCf[j][k];
  Block4 out;
  for (int i = 0; i < 16; i++) out[size_t(i)] = w[i / 4][i % 4];
  return out;
}

Block4 random_block(unsigned& seed, int lo, int hi) {
  Block4 b;
  for (int& v : b) {
    seed = seed * 1103515245u + 12345u;
    v = lo + int((seed >> 16) % unsigned(hi - lo + 1));
  }
  return b;
}

}  // namespace

// ---- the transform -----------------------------------------------------------------------------

TEST(transform_rows_are_orthogonal_with_lengths_4_10_4_10) {
  // Orthogonal: no row can be made from the others, so nothing is lost. Not
  // equal lengths: that is the scaling the quantiser has to carry.
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++) {
      int dot = 0;
      for (int k = 0; k < 4; k++) dot += kCf[i][k] * kCf[j][k];
      CHECK_EQ(dot, i != j ? 0 : (i % 2 ? 10 : 4));
    }
}

TEST(transform_butterflies_equal_the_matrix_definition) {
  unsigned seed = 7;
  for (int n = 0; n < 1000; n++) {
    Block4 x = random_block(seed, -255, 255);
    CHECK(forward_transform(x) == matrix_forward(x));
  }
}

TEST(transform_a_flat_block_is_all_dc) {
  // Every pixel 37: the average carries everything, the 15 others are exactly 0.
  Block4 x;
  x.fill(37);
  Block4 w = forward_transform(x);
  CHECK_EQ(w[0], 16 * 37);
  for (int i = 1; i < 16; i++) CHECK_EQ(w[size_t(i)], 0);
  // A left-to-right slope: only the first ROW of coefficients (horizontal frequencies).
  Block4 s;
  for (int i = 0; i < 16; i++) s[size_t(i)] = 10 * (i % 4);
  Block4 ws = forward_transform(s);
  for (int i = 4; i < 16; i++) CHECK_EQ(ws[size_t(i)], 0);
  CHECK(ws[1] != 0);
}

TEST(transform_inverse_of_a_dc_only_block) {
  // The decoder side: a DC of 64 * k (after dequantisation) gives k everywhere.
  Block4 d{};
  d[0] = 64 * 25;
  Block4 x = inverse_transform(d);
  for (int v : x) CHECK_EQ(v, 25);
}

// ---- quantisation ------------------------------------------------------------------------------

TEST(transform_decoder_scale_follows_the_published_step_sizes) {
  // V = Qstep * PF * 64, PF = 1/4, 2/5, sqrt(1/10) for the three position
  // classes; Qstep(QP 0..5) = 0.625 0.6875 0.8125 0.875 1 1.125.
  const double qstep[6] = {0.625, 0.6875, 0.8125, 0.875, 1.0, 1.125};
  const double pf[3] = {0.25, 0.4, std::sqrt(0.1)};
  const int pos_of_class[3] = {0, 5, 1};
  for (int q = 0; q < 6; q++)
    for (int c = 0; c < 3; c++) {
      Block4 one{};
      one[size_t(pos_of_class[c])] = 1;
      int v = dequantise(one, q)[size_t(pos_of_class[c])];
      CHECK(std::fabs(v - qstep[q] * pf[c] * 64) <= 1.0);
    }
}

TEST(transform_step_size_doubles_every_6_qp) {
  for (int qp = 0; qp + 6 <= kMaxQp; qp++)
    for (int pos = 0; pos < 16; pos++) {
      Block4 one{};
      one[size_t(pos)] = 1;
      int coarse = dequantise(one, qp + 6)[size_t(pos)], fine = dequantise(one, qp)[size_t(pos)];
      CHECK_EQ(coarse, 2 * fine);
    }
}

TEST(transform_encoder_and_decoder_tables_fit_together) {
  // quantise() then dequantise() must give back about 64x the coefficient
  // divided by the transform's own gain, i.e. MF * V = 2^17 * (1, 16/25, 4/5)
  // for the three classes. Checked through the functions, at QP 0..5.
  const double want[3] = {1.0, 16.0 / 25.0, 0.8};
  const int pos_of_class[3] = {0, 5, 1};
  for (int q = 0; q < 6; q++)
    for (int c = 0; c < 3; c++) {
      // A large coefficient so rounding hardly matters: level = W * MF / 2^15.
      Block4 w{};
      w[size_t(pos_of_class[c])] = 1 << 20;
      int level = quantise(w, q)[size_t(pos_of_class[c])];
      Block4 one{};
      one[size_t(pos_of_class[c])] = 1;
      int v = dequantise(one, q)[size_t(pos_of_class[c])];
      double mf = double(level) * 32768.0 / double(1 << 20);
      CHECK(std::fabs(mf * v / 131072.0 - want[c]) < 0.002);
    }
}

TEST(transform_round_trip_error_grows_with_qp) {
  // Through quantiser and back: at QP 0 nearly exact, and the worst error
  // grows (never shrinks) as the step size grows.
  unsigned seed = 3;
  int last = 0;
  for (int qp : {0, 12, 24, 36, 48}) {
    int worst = 0;
    for (int n = 0; n < 300; n++) {
      Block4 x = random_block(seed, -128, 127);
      Block4 back = inverse_transform(dequantise(quantise(forward_transform(x), qp), qp));
      for (int i = 0; i < 16; i++) worst = std::max(worst, std::abs(back[size_t(i)] - x[size_t(i)]));
    }
    if (qp == 0) CHECK(worst <= 1);
    CHECK(worst >= last);
    last = worst;
  }
}

TEST(transform_zigzag_and_chroma_qp_from_the_standard) {
  const int zz[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};  // Table 8-13
  std::set<int> seen;
  for (int i = 0; i < 16; i++) {
    CHECK_EQ(kZigzag4x4[size_t(i)], zz[i]);
    seen.insert(kZigzag4x4[size_t(i)]);
  }
  CHECK_EQ(seen.size(), size_t(16));
  // Table 8-15: the same below 30, then gentler.
  CHECK_EQ(chroma_qp(0), 0);
  CHECK_EQ(chroma_qp(29), 29);
  CHECK_EQ(chroma_qp(30), 29);
  CHECK_EQ(chroma_qp(34), 32);
  CHECK_EQ(chroma_qp(39), 35);
  CHECK_EQ(chroma_qp(51), 39);
}

// ---- one frame -----------------------------------------------------------------------------------

TEST(transform_exp_golomb_lengths) {
  CHECK_EQ(exp_golomb_bits(0), 1);
  CHECK_EQ(exp_golomb_bits(1), 3);
  CHECK_EQ(exp_golomb_bits(2), 3);
  CHECK_EQ(exp_golomb_bits(3), 5);
  CHECK_EQ(exp_golomb_bits(6), 5);
  CHECK_EQ(exp_golomb_bits(7), 7);
  Block4 zero{};
  CHECK_EQ(estimate_block_bits(zero), 1);
}

TEST(transform_frame_quality_and_size_fall_as_qp_rises) {
  Frame f = test_pattern(320, 180, 42);
  double last_psnr = 1e10;
  int64_t last_bits = int64_t(1) << 60;
  for (int qp : {0, 10, 20, 30, 40, 51}) {
    SpatialResult r = code_spatial(f, qp);
    CHECK(r.y.psnr <= last_psnr);
    CHECK(r.est_bits() <= last_bits);
    last_psnr = r.y.psnr;
    last_bits = r.est_bits();
    if (qp == 0) CHECK(r.y.psnr > 50);   // near lossless
    if (qp == 51) CHECK(r.y.psnr < 35);  // visibly damaged
  }
}

TEST(transform_flat_areas_cost_one_level_per_block) {
  // A block inside a colour bar is flat: after the transform only DC is left,
  // so it is coded with at most one non-zero level. It comes back exactly flat,
  // but its brightness is quantised too. The DC step in pixel units is Qstep / 4
  // (5 levels at QP 30, 16 at QP 40), and the error can reach 2/3 of it, not
  // 1/2: the encoder adds only 1/3 of a step before cutting (f = 2^qbits / 3),
  // so it rounds towards 0 — a "dead zone" that turns more small values into
  // cheap zeros. Seen: cyan 170 -> 160 at QP 40.
  Frame f = test_pattern(640, 360, 0);
  for (int qp : {20, 30, 40}) {
    const double qstep = 0.625 * std::pow(2.0, qp / 6) * (qp % 6 == 0 ? 1.0 : qp % 6 == 1 ? 1.1 : qp % 6 == 2 ? 1.3 : qp % 6 == 3 ? 1.4 : qp % 6 == 4 ? 1.6 : 1.8);
    for (int bar = 0; bar < 8; bar++) {
      int x = bar * 80 + 40, y = 200;  // below the box, inside the bar
      BlockTrace t = trace_block(f, x - x % 4, y, qp);
      int nz = 0;
      for (int v : t.levels) nz += v != 0;
      CHECK(nz <= 1);
      for (int v : t.rebuilt) CHECK_EQ(v, t.rebuilt[0]);                     // exactly flat
      CHECK(std::abs(t.rebuilt[0] - t.pixels[0]) <= qstep / 4 * 2 / 3 + 1);   // 2/3 of a DC step
    }
  }
}
