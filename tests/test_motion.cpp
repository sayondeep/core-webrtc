// Step 25 — motion search, P-frames, a GOP, and what a lost macroblock does.
//
// The references are constructed, not recorded: a picture shifted by a known
// amount must give that vector back; a picture that did not change must cost
// one bit per macroblock; an independent decoder loop must rebuild exactly the
// encoder's frames. Small pictures, so the full search stays fast on the P4.

#include <cstdlib>

#include "test.h"
#include "video/motion.h"
#include "video/pattern.h"
#include "video/spatial.h"

using namespace wr;
using namespace wr::video;

namespace {

// Random texture: every 16x16 area looks different, so a match is unambiguous.
Bytes noise(int w, int h, unsigned seed) {
  Bytes p(size_t(w) * size_t(h));
  for (auto& v : p) {
    seed = seed * 1103515245u + 12345u;
    v = uint8_t(20 + (seed >> 16) % 200);
  }
  return p;
}

int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// out(x, y) = in(x - sx, y - sy): the content moved by (sx, sy).
Bytes shifted(const Bytes& in, int w, int h, int sx, int sy) {
  Bytes out(in.size());
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      out[size_t(y * w + x)] = in[size_t(clampi(y - sy, 0, h - 1) * w + clampi(x - sx, 0, w - 1))];
  return out;
}

int differing_pixels(const Frame& a, const Frame& b) {
  int n = 0;
  for (size_t i = 0; i < a.y.size(); i++) n += a.y[i] != b.y[i];
  return n;
}

}  // namespace

TEST(motion_sad_is_zero_for_a_match_and_adds_up_differences) {
  Bytes a = noise(32, 32, 1), b = a;
  CHECK_EQ(sad16(a, b, 32, 32, 16, 16, {0, 0}), 0);
  for (auto& v : b) v = uint8_t(v + 3);
  CHECK_EQ(sad16(a, b, 32, 32, 16, 16, {0, 0}), 256 * 3);
}

TEST(motion_full_search_finds_a_known_shift) {
  const int w = 64, h = 64;
  Bytes ref = noise(w, h, 2);
  // Content moved right 3 and up 2: the block came from 3 left, 2 down.
  Bytes cur = shifted(ref, w, h, 3, -2);
  SearchResult r = full_search(cur, ref, w, h, 16, 16, 8);
  CHECK(r.mv == (MotionVector{-3, 2}));
  CHECK_EQ(r.sad, 0);
  CHECK(r.zero_sad > 0);
  // At the picture's edge the vector points OUTSIDE it, into repeated edge pixels.
  r = full_search(cur, ref, w, h, 0, 0, 8);
  CHECK(r.mv == (MotionVector{-3, 2}));
  CHECK_EQ(r.sad, 0);
  // The largest shift the range allows is found; one more is not.
  Bytes far = shifted(ref, w, h, -8, 8);
  CHECK(full_search(far, ref, w, h, 16, 16, 8).mv == (MotionVector{8, -8}));
  Bytes too_far = shifted(ref, w, h, 10, 0);
  CHECK(full_search(too_far, ref, w, h, 16, 16, 8).sad > 0);
}

TEST(motion_still_and_flat_areas_keep_the_zero_vector) {
  // Every vector matches a flat area equally well; (0, 0) is tried first and
  // only a strictly better one replaces it, so no random vectors appear.
  Bytes flat(64 * 64, 90);
  CHECK(full_search(flat, flat, 64, 64, 16, 16, 8).mv == (MotionVector{0, 0}));
  Bytes n = noise(64, 64, 3);
  CHECK(full_search(n, n, 64, 64, 32, 16, 8).mv == (MotionVector{0, 0}));
}

TEST(motion_vector_predictor_is_the_median_of_three_neighbours) {
  // Per component: x from {1, 3, 2}, y from {5, -2, 9}.
  CHECK(median_predictor({1, 5}, {3, -2}, {2, 9}) == (MotionVector{2, 5}));
  CHECK(median_predictor({4, 4}, {4, 4}, {-7, 30}) == (MotionVector{4, 4}));  // one odd neighbour is ignored
}

TEST(motion_an_unchanged_picture_costs_one_bit_per_macroblock) {
  Frame start = encode_frame(test_pattern(96, 64, 7), nullptr, 28, 0).rebuilt;
  EncodeResult p = encode_frame(start, &start, 28, 8);
  CHECK(p.coded.type == FrameType::P);
  CHECK_EQ(p.stats.macroblocks, 6 * 4);
  CHECK_EQ(p.stats.skipped, p.stats.macroblocks);
  CHECK_EQ(p.stats.total_bits(), int64_t(p.stats.macroblocks));
  CHECK(p.rebuilt.y == start.y && p.rebuilt.u == start.u && p.rebuilt.v == start.v);
}

TEST(motion_a_p_frame_of_moving_video_is_much_smaller_than_an_i_frame) {
  const int w = 160, h = 96, qp = 28;
  EncodeResult i = encode_frame(test_pattern(w, h, 0), nullptr, qp, 0);
  Frame ref = i.rebuilt;
  for (int n = 1; n <= 3; n++) {
    EncodeResult p = encode_frame(test_pattern(w, h, n), &ref, qp, 8);
    CHECK(p.stats.total_bits() * 4 < i.stats.total_bits());
    CHECK(p.psnr_y > i.psnr_y - 3);  // and not by being worse
    CHECK(p.stats.skipped > 0);       // the bars and the ramp did not change
    ref = p.rebuilt;
  }
  // The box moves 4 pixels right per frame: its macroblocks take their
  // prediction from 4 pixels LEFT. At least one does, exactly.
  EncodeResult p = encode_frame(test_pattern(w, h, 4), &ref, qp, 8);
  int left4 = 0;
  for (const Macroblock& mb : p.coded.mbs) left4 += mb.mv == (MotionVector{-4, 0});
  CHECK(left4 > 0);
}

TEST(motion_the_decoder_rebuilds_exactly_the_encoders_reference) {
  // The receiver's own loop, fed only the coded frames, must end with the
  // same bytes the encoder predicted from, every frame of the GOP.
  const int w = 96, h = 64;
  Frame enc_ref, dec;
  for (int n = 0; n < 6; n++) {
    EncodeResult r = encode_frame(test_pattern(w, h, n), n ? &enc_ref : nullptr, 30, 8);
    dec = decode_frame(r.coded, n ? &dec : nullptr);
    CHECK(dec.y == r.rebuilt.y && dec.u == r.rebuilt.u && dec.v == r.rebuilt.v);
    enc_ref = r.rebuilt;
  }
}

TEST(motion_predicting_from_the_original_makes_the_decoder_drift) {
  // The WRONG encoder: its reference is the original frame, which the decoder
  // never has. Its quantisation errors are never corrected, so they pile up.
  const int w = 96, h = 64, qp = 36;
  Frame good_ref, good_dec, bad_dec;
  double good_last = 0, bad_last = 0;
  for (int n = 0; n < 8; n++) {
    Frame src = test_pattern(w, h, n);
    Frame orig_prev = n ? test_pattern(w, h, n - 1) : Frame{};
    EncodeResult good = encode_frame(src, n ? &good_ref : nullptr, qp, 8);
    EncodeResult bad = encode_frame(src, n ? &orig_prev : nullptr, qp, 8);
    good_dec = decode_frame(good.coded, n ? &good_dec : nullptr);
    bad_dec = decode_frame(bad.coded, n ? &bad_dec : nullptr);
    good_ref = good.rebuilt;
    good_last = psnr(src.y, good_dec.y), bad_last = psnr(src.y, bad_dec.y);
    if (n == 0) CHECK(bad_dec.y == good_dec.y);  // the I-frame is the same for both
  }
  CHECK(bad_last < good_last - 1);
}

TEST(motion_a_lost_macroblock_spreads_until_the_next_i_frame) {
  const int w = 160, h = 96, gop = 4, cols = 10;
  const int lost = 1 * cols + 0;  // column 0, row 1: on the moving box in frame 1
  Frame enc_ref, clean, damaged;
  int prev_diff = 0;
  for (int n = 0; n < 8; n++) {
    const bool intra = n % gop == 0;
    EncodeResult r = encode_frame(test_pattern(w, h, n), intra ? nullptr : &enc_ref, 28, 8);
    enc_ref = r.rebuilt;
    clean = decode_frame(r.coded, intra ? nullptr : &clean);
    EncodedFrame got = r.coded;
    if (n == 1) conceal_macroblock(got, lost);
    damaged = decode_frame(got, intra ? nullptr : &damaged);
    int diff = differing_pixels(clean, damaged);
    if (n == 0) CHECK_EQ(diff, 0);
    if (n >= 1 && n < gop) {
      CHECK(diff > 0);  // still wrong: every P-frame copies the error forward
      if (n > 1) {
        // ... and it moved with the box: wrong pixels outside the lost block.
        int outside = 0;
        for (int y = 0; y < h; y++)
          for (int x = 0; x < w; x++)
            if (clean.Y(x, y) != damaged.Y(x, y) && !(x < 16 && y >= 16 && y < 32)) outside++;
        CHECK(outside > 0);
      }
    }
    if (n >= gop) CHECK_EQ(diff, 0);  // the I-frame cleared it
    prev_diff = diff;
  }
  CHECK_EQ(prev_diff, 0);
}

TEST(motion_odd_vectors_average_two_chroma_samples) {
  // Chroma has half the resolution: a 1-pixel luma vector is half a chroma
  // sample, predicted as the rounded average of the two neighbours.
  Frame ref = Frame::make(16, 16);
  for (int y = 0; y < 8; y++)
    for (int x = 0; x < 8; x++) ref.U(x, y) = uint8_t(10 * x + y), ref.V(x, y) = uint8_t(200 - 7 * y);
  EncodedFrame f;
  f.type = FrameType::P, f.width = 16, f.height = 16, f.qp = 28;
  f.mbs.resize(1);
  f.mbs[0].inter = true;
  f.mbs[0].mv = {1, 0};
  Frame p = predict_frame(f, &ref);
  CHECK_EQ(p.U(2, 3), (ref.U(2, 3) + ref.U(3, 3) + 1) / 2);
  f.mbs[0].mv = {0, -3};  // 1.5 chroma rows up: between rows y-2 and y-1
  p = predict_frame(f, &ref);
  CHECK_EQ(p.V(4, 5), (ref.V(4, 3) + ref.V(4, 4) + 1) / 2);
  f.mbs[0].mv = {2, 2};   // whole chroma samples: a plain copy
  p = predict_frame(f, &ref);
  CHECK_EQ(p.U(2, 3), ref.U(3, 4));
}
