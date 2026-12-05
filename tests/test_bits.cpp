// Step 26 — H.264's bit-level syntax: u(n), Exp-Golomb ue(v) / se(v) / te(v),
// rbsp_trailing_bits, and never reading past the end.
//
// Independent references: the bit strings of H.264 Table 9-2 (codeNum ->
// Exp-Golomb code), the signed mapping of Table 9-3, and a real SPS written
// by x264 (through ffmpeg), which ffprobe reports as Constrained Baseline,
// level 3.0, 640x360.

#include <cstdint>
#include <string>

#include "h264/bits.h"
#include "test.h"
#include "video/spatial.h"

using namespace wr;
using namespace wr::h264;

namespace {

std::string bits_of(const BitWriter& w) {
  std::string s;
  for (size_t i = 0; i < w.bit_count(); i++) s += char('0' + (w.bytes()[i / 8] >> (7 - i % 8) & 1));
  return s;
}

}  // namespace

TEST(bits_ue_codes_match_table_9_2) {
  // Table 9-2's patterns, written out: 1, 01x0, 001x1x0, ...
  const char* expected[] = {"1",       "010",     "011",     "00100",   "00101",    "00110",    "00111",
                            "0001000", "0001001", "0001010", "0001110", "0001111", "000010000"};
  const uint32_t values[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 13, 14, 15};
  for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
    BitWriter w;
    w.ue(values[i]);
    CHECK_EQ(bits_of(w), std::string(expected[i]));
    BitReader r(w.bytes());
    CHECK_EQ(r.ue(), values[i]);
    CHECK_EQ(r.position(), w.bit_count());
  }
}

TEST(bits_se_mapping_matches_table_9_3) {
  // codeNum 0 1 2 3 4 5 6  ->  0 1 -1 2 -2 3 -3: positive first.
  const int32_t expected[] = {0, 1, -1, 2, -2, 3, -3};
  for (uint32_t k = 0; k < 7; k++) {
    BitWriter w;
    w.ue(k);
    BitReader r(w.bytes());
    CHECK_EQ(r.se(), expected[k]);
    BitWriter back;
    back.se(expected[k]);
    CHECK_EQ(bits_of(back), bits_of(w));
  }
}

TEST(bits_exp_golomb_round_trips_including_the_extremes) {
  BitWriter w;
  for (uint32_t k = 0; k < 70000; k++) w.ue(k);
  const uint32_t big[] = {0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFEu};  // 2^32 - 2 is the largest ue
  for (uint32_t k : big) w.ue(k);
  for (int32_t v = -5000; v <= 5000; v++) w.se(v);
  w.se(INT32_MAX);
  w.se(-INT32_MAX);
  CHECK(w.ok());
  BitReader r(w.bytes());
  for (uint32_t k = 0; k < 70000; k++)
    if (r.ue() != k) CHECK(false);
  for (uint32_t k : big) CHECK_EQ(r.ue(), k);
  for (int32_t v = -5000; v <= 5000; v++)
    if (r.se() != v) CHECK(false);
  CHECK_EQ(r.se(), INT32_MAX);
  CHECK_EQ(r.se(), -INT32_MAX);
  CHECK(r.ok());
  // What cannot be written is refused, not wrapped around.
  BitWriter bad;
  bad.ue(0xFFFFFFFFu);
  CHECK(!bad.ok());
  BitWriter bad2;
  bad2.se(INT32_MIN);
  CHECK(!bad2.ok());
}

TEST(bits_code_lengths_are_the_ones_steps_24_and_25_estimated_with) {
  // The size estimates used video::exp_golomb_bits(); the real code agrees.
  for (uint32_t k : {0u, 1u, 2u, 3u, 7u, 100u, 255u, 256u, 65535u, 1000000u}) {
    BitWriter w;
    w.ue(k);
    CHECK_EQ(int(w.bit_count()), video::exp_golomb_bits(k));
  }
}

TEST(bits_fixed_width_fields_cross_byte_boundaries) {
  const Bytes d = {0xA5, 0x3C, 0xFF, 0x00, 0x81, 0x7E};  // 10100101 00111100 11111111 00000000 10000001 01111110
  BitReader r(d);
  CHECK_EQ(r.u(0), 0u);
  CHECK_EQ(r.u(3), 0b101u);
  CHECK_EQ(r.u(7), 0b0010100u);
  CHECK_EQ(r.u(6), 0b111100u);
  CHECK_EQ(r.u(32), 0xFF00817Eu);
  CHECK(r.ok());
  CHECK_EQ(r.bits_left(), 0u);
  BitWriter w;
  w.u(3, 0b101), w.u(7, 0b0010100), w.u(6, 0b111100), w.u(32, 0xFF00817Eu);
  CHECK(w.bytes() == d);
}

TEST(bits_reading_past_the_end_is_a_sticky_error_not_a_crash) {
  const Bytes one = {0xFF};
  BitReader r(one);
  CHECK_EQ(r.u(9), 0u);  // 9 bits from 8
  CHECK(!r.ok());
  CHECK_EQ(r.u(1), 0u);  // and it stays failed
  CHECK_EQ(r.ue(), 0u);
  CHECK(!r.ok());
  CHECK(!r.more_rbsp_data());

  // A code cut off in the middle: 15 zeros, the 1, then 15 bits that are not there.
  const Bytes cut = {0x00, 0x01};
  BitReader c(cut);
  CHECK_EQ(c.ue(), 0u);
  CHECK(!c.ok());

  // 32 leading zeros: longer than any legal code (corrupt or hostile data).
  const Bytes zeros = {0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00};
  BitReader z(zeros);
  CHECK_EQ(z.ue(), 0u);
  CHECK(!z.ok());
  // ... while 31 zeros is the longest legal one: 2^31 - 1 + the 31 bits after.
  BitWriter w;
  w.ue(0xFFFFFFFEu);
  CHECK_EQ(w.bit_count(), 63u);
  BitReader ok(w.bytes());
  CHECK_EQ(ok.ue(), 0xFFFFFFFEu);
  CHECK(ok.ok());

  BitReader empty(nullptr, 0);
  CHECK_EQ(empty.ue(), 0u);
  CHECK(!empty.ok());
}

TEST(bits_trailing_bits_end_an_rbsp) {
  BitWriter w;
  w.ue(5), w.flag(true), w.se(-3);
  w.rbsp_trailing_bits();
  CHECK(w.byte_aligned());
  Bytes data = w.bytes();
  data.push_back(0);  // zero bytes after the stop bit are allowed (padding)
  data.push_back(0);
  BitReader r(data);
  CHECK(r.more_rbsp_data());
  CHECK_EQ(r.ue(), 5u);
  CHECK(r.flag());
  CHECK(r.more_rbsp_data());
  CHECK_EQ(r.se(), -3);
  CHECK(!r.more_rbsp_data());  // only the trailing bits are left
  CHECK(r.rbsp_trailing_bits());
  CHECK(r.ok());

  // Exactly a byte of syntax: the trailing bits are a whole byte 0x80.
  BitWriter full;
  full.u(8, 0x5A);
  full.rbsp_trailing_bits();
  CHECK(full.bytes() == (Bytes{0x5A, 0x80}));

  // Missing stop bit: not an RBSP.
  const Bytes no_stop = {0x5A, 0x00};
  BitReader n(no_stop);
  n.u(8);
  CHECK(!n.rbsp_trailing_bits());
}

TEST(bits_te_is_one_inverted_bit_when_the_range_is_one) {
  BitWriter w;
  w.te(1, 0), w.te(1, 1), w.te(5, 3);
  CHECK_EQ(bits_of(w), std::string("10") + "00100");
  BitReader r(w.bytes());
  CHECK_EQ(r.te(1), 0u);
  CHECK_EQ(r.te(1), 1u);
  CHECK_EQ(r.te(5), 3u);
}

TEST(bits_read_a_real_sps_written_by_x264) {
  // The SPS of a 640x360 Constrained Baseline stream, after its NAL header 0x67,
  // up to just before its first emulation-prevention byte (Step 27 removes those).
  const Bytes sps = {0x42, 0xc0, 0x1e, 0xd9, 0x00, 0xa0, 0x2f, 0xf9, 0x70, 0x11, 0x00, 0x00};
  BitReader r(sps);
  CHECK_EQ(r.u(8), 66u);   // profile_idc: Baseline
  CHECK(r.flag());         // constraint_set0: obeys Baseline's limits
  CHECK(r.flag());         // constraint_set1: and Main's -> "Constrained Baseline"
  CHECK_EQ(r.u(6), 0u);    // constraint_set2..5, reserved
  CHECK_EQ(r.u(8), 30u);   // level_idc: 3.0
  CHECK_EQ(r.ue(), 0u);    // seq_parameter_set_id
  CHECK_EQ(r.ue(), 0u);    // log2_max_frame_num_minus4
  uint32_t poc_type = r.ue();
  CHECK_EQ(poc_type, 2u);  // picture order = decoding order: no B-frames
  CHECK_EQ(r.ue(), 3u);    // max_num_ref_frames (x264's default)
  CHECK(!r.flag());        // gaps_in_frame_num_value_allowed_flag
  CHECK_EQ(r.ue(), 39u);   // pic_width_in_mbs_minus1:  40 x 16 = 640
  CHECK_EQ(r.ue(), 22u);   // pic_height_in_map_units_minus1: 23 x 16 = 368
  CHECK(r.flag());         // frame_mbs_only_flag: progressive
  CHECK(r.flag());         // direct_8x8_inference_flag
  CHECK(r.flag());         // frame_cropping_flag
  CHECK_EQ(r.ue(), 0u);    // left
  CHECK_EQ(r.ue(), 0u);    // right
  CHECK_EQ(r.ue(), 0u);    // top
  CHECK_EQ(r.ue(), 4u);    // bottom: 4 x 2 rows -> 368 - 8 = 360
  CHECK(r.flag());         // vui_parameters_present_flag
  CHECK(r.ok());
}
