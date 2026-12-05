// Step 23 — raw video: RGB <-> YUV (BT.601, limited range), 4:2:0 subsampling,
// the layouts (I420, YV12, NV12, the P4 encoder's O_UYY_E_VYY), the test pattern.
//
// References that share nothing with our code: the 100 % colour-bar values of
// BT.601 limited range (published in the standard's tables and every video
// test-signal reference), and tiny frames whose bytes are written out by hand.

#include <cstdlib>
#include <string>

#include "test.h"
#include "video/color.h"
#include "video/frame.h"
#include "video/layout.h"
#include "video/pattern.h"

using namespace wr;
using namespace wr::video;

namespace {

int diff(int a, int b) { return std::abs(a - b); }

}  // namespace

// ---- colour ------------------------------------------------------------------------------------

TEST(video_bt601_colour_bars) {
  // 100 % bars in BT.601 limited range: (R,G,B) -> (Y, Cb, Cr) as the standard
  // gives them. Exact: with coefficients rounded to 1/256 (the common 8-bit
  // formula) four of these come out one code off in Y.
  struct Bar {
    const char* name;
    Rgb rgb;
    Yuv want;
  };
  const Bar bars[] = {
      {"white", {255, 255, 255}, {235, 128, 128}}, {"yellow", {255, 255, 0}, {210, 16, 146}},
      {"cyan", {0, 255, 255}, {170, 166, 16}},     {"green", {0, 255, 0}, {145, 54, 34}},
      {"magenta", {255, 0, 255}, {106, 202, 222}}, {"red", {255, 0, 0}, {81, 90, 240}},
      {"blue", {0, 0, 255}, {41, 240, 110}},       {"black", {0, 0, 0}, {16, 128, 128}},
  };
  for (const Bar& b : bars) {
    Yuv got = rgb_to_yuv(b.rgb);
    CHECK_EQ(int(got.y), int(b.want.y));
    CHECK_EQ(int(got.u), int(b.want.u));
    CHECK_EQ(int(got.v), int(b.want.v));
  }
}

TEST(video_grey_has_no_colour_and_y_stays_in_limited_range) {
  int last_y = 0;
  for (int g = 0; g < 256; g++) {
    Yuv c = rgb_to_yuv({uint8_t(g), uint8_t(g), uint8_t(g)});
    CHECK_EQ(int(c.u), 128);  // R = G = B: no colour difference at all
    CHECK_EQ(int(c.v), 128);
    CHECK(c.y >= 16 && c.y <= 235);
    CHECK(c.y >= last_y);  // brighter grey, never a darker Y
    last_y = c.y;
  }
}

TEST(video_rgb_yuv_round_trip_is_close) {
  // Limited range has 220 Y codes for 256 RGB levels, so a round trip cannot
  // be exact; it must stay within a few levels for every colour.
  int worst = 0;
  for (int r = 0; r < 256; r += 15)
    for (int g = 0; g < 256; g += 15)
      for (int b = 0; b < 256; b += 15) {
        Rgb back = yuv_to_rgb(rgb_to_yuv({uint8_t(r), uint8_t(g), uint8_t(b)}));
        int d = std::max(diff(back.r, r), std::max(diff(back.g, g), diff(back.b, b)));
        if (d > worst) worst = d;
      }
  CHECK(worst <= 3);
}

// ---- frames and subsampling --------------------------------------------------------------------

TEST(video_frame_sizes_even_and_odd) {
  CHECK_EQ(Frame::size_420(640, 360), size_t(640 * 360 * 3 / 2));
  CHECK_EQ(Frame::size_420(5, 3), size_t(15 + 2 * 3 * 2));  // chroma 3x2: rounded up
  Frame f = Frame::make(5, 3);
  CHECK_EQ(f.u.size(), size_t(6));
  CHECK_EQ(int(f.Y(4, 2)), 16);  // black
  // The number behind "why we compress": 1080p30 raw.
  CHECK_EQ(Frame::size_420(1920, 1080) * 30 * 8, size_t(746496000));
}

TEST(video_chroma_is_the_average_of_each_2x2_block) {
  // 4x2 pixels: left block all red, right block two red + two green.
  const Rgb R{255, 0, 0}, G{0, 255, 0};
  const Rgb px[8] = {R, R, R, G, R, R, R, G};
  Bytes rgb;
  for (Rgb c : px) rgb.insert(rgb.end(), {c.r, c.g, c.b});
  Frame f = rgb_to_i420(rgb.data(), 4, 2);
  CHECK_EQ(f.u.size(), size_t(2));
  Yuv red = rgb_to_yuv(R), mix = rgb_to_yuv({128, 128, 0});  // the average of 2 red + 2 green
  CHECK(f.U(0, 0) == red.u && f.V(0, 0) == red.v);
  CHECK(f.U(1, 0) == mix.u && f.V(1, 0) == mix.v);
  // Y keeps full resolution: each pixel its own.
  CHECK(f.Y(2, 0) == red.y && f.Y(3, 0) == rgb_to_yuv(G).y);
}

// ---- layouts -----------------------------------------------------------------------------------

namespace {
// A 4x2 frame with every sample numbered: Y 10..17, U 20 21, V 30 31.
Frame numbered() {
  Frame f = Frame::make(4, 2);
  for (int i = 0; i < 8; i++) f.y[size_t(i)] = uint8_t(10 + i);
  f.u = {20, 21};
  f.v = {30, 31};
  return f;
}
Bytes b(std::initializer_list<int> v) {
  Bytes out;
  for (int x : v) out.push_back(uint8_t(x));
  return out;
}
}  // namespace

TEST(video_layouts_byte_by_byte) {
  Frame f = numbered();
  CHECK(to_i420_bytes(f) == b({10, 11, 12, 13, 14, 15, 16, 17, 20, 21, 30, 31}));
  CHECK(to_yv12_bytes(f) == b({10, 11, 12, 13, 14, 15, 16, 17, 30, 31, 20, 21}));
  CHECK(to_nv12_bytes(f) == b({10, 11, 12, 13, 14, 15, 16, 17, 20, 30, 21, 31}));
  // O_UYY_E_VYY: line 1 = U Y Y U Y Y, line 2 = V Y Y V Y Y.
  CHECK(to_o_uyy_e_vyy_bytes(f) == b({20, 10, 11, 21, 12, 13, 30, 14, 15, 31, 16, 17}));
}

TEST(video_layouts_round_trip_and_refuse_wrong_sizes) {
  Frame f = test_pattern(64, 36, 7);
  Frame g;
  Bytes i420 = to_i420_bytes(f), nv12 = to_nv12_bytes(f), p4 = to_o_uyy_e_vyy_bytes(f);
  CHECK(i420.size() == Frame::size_420(64, 36) && nv12.size() == i420.size() && p4.size() == i420.size());
  CHECK(from_i420_bytes(i420.data(), i420.size(), 64, 36, g) && g.y == f.y && g.u == f.u && g.v == f.v);
  CHECK(from_nv12_bytes(nv12.data(), nv12.size(), 64, 36, g) && g.y == f.y && g.u == f.u && g.v == f.v);
  CHECK(from_o_uyy_e_vyy_bytes(p4.data(), p4.size(), 64, 36, g) && g.y == f.y && g.u == f.u && g.v == f.v);
  CHECK(!from_i420_bytes(i420.data(), i420.size() - 1, 64, 36, g));
  CHECK(!from_nv12_bytes(nv12.data(), nv12.size(), 64, 35, g));
  CHECK(to_o_uyy_e_vyy_bytes(Frame::make(5, 4)).empty());  // the encoder needs even sizes
  CHECK(!from_o_uyy_e_vyy_bytes(p4.data(), p4.size(), 63, 36, g));
}

TEST(video_swapped_u_and_v_turn_red_into_blue) {
  // The classic layout mistake: YV12 bytes read as I420. Nothing fails; the
  // colours are wrong. Red's (Cb 90, Cr 240) becomes (Cb 240, Cr 90): blue-violet.
  Bytes rgb;
  for (int i = 0; i < 4; i++) rgb.insert(rgb.end(), {255, 0, 0});
  Frame red = rgb_to_i420(rgb.data(), 2, 2);
  Bytes wrong = to_yv12_bytes(red);
  Frame misread;
  CHECK(from_i420_bytes(wrong.data(), wrong.size(), 2, 2, misread));
  Rgb seen = yuv_to_rgb({misread.Y(0, 0), misread.U(0, 0), misread.V(0, 0)});
  CHECK(seen.b > 200 && seen.r < 120);  // was (255, 0, 0)
}

// ---- the test pattern --------------------------------------------------------------------------

TEST(video_pattern_bars_ramp_and_box) {
  const int w = 640, h = 360;
  Frame f = test_pattern(w, h, 0);
  // The middle of each bar (below the box) has exactly that bar's colour.
  const Rgb bars[8] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
                       {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {0, 0, 0}};
  for (int i = 0; i < 8; i++) {
    int x = w * i / 8 + w / 16, y = h * 2 / 3 - 4;
    Yuv want = rgb_to_yuv(bars[i]);
    CHECK_EQ(int(f.Y(x, y)), int(want.y));
    CHECK_EQ(int(f.U(x / 2, y / 2)), int(want.u));
    CHECK_EQ(int(f.V(x / 2, y / 2)), int(want.v));
  }
  // The grey ramp: no colour, from black to white.
  int ry = h - 2;
  for (int x = 0; x < w / 2; x += 2) CHECK(f.U(x / 2, ry / 2) == 128 && f.V(x / 2, ry / 2) == 128);
  CHECK_EQ(int(f.Y(0, ry)), 16);
  CHECK_EQ(int(f.Y(w / 2 - 1, ry)), 235);

  // The box moves 4 pixels per frame: find its black left border on the row
  // through its middle (the bars there are white, yellow ... none black but the last).
  auto box_left = [&](const Frame& fr) {
    int y = (h * 2 / 3 - (h * 2 / 3) / 3) / 2 + 10;
    for (int x = 0; x < w * 7 / 8; x++)
      if (fr.Y(x, y) == 16) return x;
    return -1;
  };
  CHECK_EQ(box_left(f), 0);
  CHECK_EQ(box_left(test_pattern(w, h, 1)), 4);
  CHECK_EQ(box_left(test_pattern(w, h, 10)), 40);
}

TEST(video_pattern_is_deterministic_and_counts_frames) {
  Frame a = test_pattern(320, 180, 41), b = test_pattern(320, 180, 41), c = test_pattern(320, 180, 42);
  CHECK(a.y == b.y && a.u == b.u && a.v == b.v);  // same number, same picture
  CHECK(a.y != c.y);                              // the box moved and the counter changed
  // Only the counter in the bottom right: blank out the box and compare again.
  auto counter_region_differs = [](const Frame& x, const Frame& y) {
    for (int yy = x.height * 2 / 3; yy < x.height; yy++)
      for (int xx = x.width / 2; xx < x.width; xx++)
        if (x.Y(xx, yy) != y.Y(xx, yy)) return true;
    return false;
  };
  CHECK(counter_region_differs(a, c));
  CHECK(!counter_region_differs(a, test_pattern(320, 180, 10041)));  // 4 digits: wraps at 10000
}
