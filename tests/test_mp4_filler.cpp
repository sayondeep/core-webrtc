// Step C1.15c2 — filler pictures (src/mp4/filler.h). Every picture is read
// back with Track A's slice-header parser (src/h264), and its macroblocks bit
// by bit: a decoder must find exactly what the comments in filler.h promise.

#include <cstdio>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "h264/bits.h"
#include "h264/nal.h"
#include "h264/pcm_encoder.h"
#include "h264/slice.h"
#include "mp4/filler.h"
#include "test.h"

using namespace wr;
using namespace wr::mp4;

namespace {

// The Constrained Baseline SPS (1280x720, 3600 macroblocks) and PPS of the writer tests.
const Bytes kSps = from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724");
const Bytes kPps = from_hex("68ce3c80");

// An SPS or PPS with changed fields, as a NAL unit (header byte, escaped).
Bytes sps_unit(const h264::Sps& s) {
  Bytes rbsp = h264::write_sps(s), out = {0x67};
  Bytes escaped = h264::escape_rbsp(rbsp.data(), rbsp.size());
  out.insert(out.end(), escaped.begin(), escaped.end());
  return out;
}
Bytes pps_unit(const h264::Pps& p) {
  Bytes rbsp = h264::write_pps(p), out = {0x68};
  Bytes escaped = h264::escape_rbsp(rbsp.data(), rbsp.size());
  out.insert(out.end(), escaped.begin(), escaped.end());
  return out;
}
h264::Sps parsed_sps(const Bytes& unit) {
  return *h264::parse_sps(h264::unescape_rbsp(unit.data() + 1, unit.size() - 1));
}
h264::Pps parsed_pps(const Bytes& unit) {
  return *h264::parse_pps(h264::unescape_rbsp(unit.data() + 1, unit.size() - 1));
}

// A filler sample (one length-prefixed NAL unit), read back.
struct Read {
  bool ok = false;
  h264::SliceHeader header;
  Bytes rbsp;  // after the NAL header byte, unescaped
};
Read read_back(const Bytes& sample, const Bytes& sps = kSps, const Bytes& pps = kPps) {
  Read r;
  h264::ParameterSets params;
  h264::NalUnit s, p, n;
  s.data = sps.data(), s.size = sps.size();
  p.data = pps.data(), p.size = pps.size();
  if (!params.add(s) || !params.add(p) || sample.size() < 5) return r;
  const size_t len = size_t(sample[0]) << 24 | size_t(sample[1]) << 16 | size_t(sample[2]) << 8 | sample[3];
  if (len != sample.size() - 4) std::printf("      read_back: length %zu for %zu bytes\n", len, sample.size() - 4);
  if (len != sample.size() - 4) return r;  // exactly one unit, its length right
  n.data = sample.data() + 4, n.size = len;
  std::string why;
  auto h = h264::parse_slice_header(n, params, &why);
  if (!h) std::printf("      read_back: %s\n", why.c_str());
  if (!h) return r;
  r.header = *h;
  r.rbsp = h264::nal_rbsp(n);
  r.ok = true;
  return r;
}

}  // namespace

TEST(filler_repeat_is_a_p_slice_of_skipped_macroblocks) {
  std::string error;
  auto f = FillerFrames::make(kSps, kPps, &error);
  CHECK_EQ(error, "");
  if (!f) return;
  CHECK_EQ(f->macroblocks(), 3600);  // 80 x 45
  Bytes sample;
  CHECK(!f->repeat(sample, &error));  // nothing to repeat yet
  CHECK(error.find("no picture") != std::string::npos);

  f->grey(sample);
  CHECK(f->repeat(sample, &error));
  Read r = read_back(sample);
  CHECK(r.ok);
  if (!r.ok) return;
  CHECK_EQ(r.header.nal_type, 1);                         // a non-IDR slice ...
  CHECK(r.header.type == h264::SliceType::P);             // ... of type P
  CHECK_EQ(r.header.frame_num, 1);                        // after the IDR's 0
  CHECK_EQ(r.header.num_ref_idx_l0, 1);
  CHECK_EQ(r.header.nal_ref_idc, 1);                      // a reference: the next repeat refers to it
  // The slice data: one number, every macroblock skipped, then the stop bit.
  h264::BitReader bits(r.rbsp);
  bits.skip(r.header.header_bits);
  CHECK_EQ(bits.ue(), 3600u);                             // mb_skip_run
  CHECK(!bits.more_rbsp_data());
  CHECK(bits.rbsp_trailing_bits() && bits.ok());
  CHECK(sample.size() <= 4 + 8);                          // about 7 bytes of H.264

  // Numbering goes on.
  CHECK(f->repeat(sample) && read_back(sample).header.frame_num == 2);
}

TEST(filler_grey_idr_is_one_byte_per_macroblock) {
  auto f = FillerFrames::make(kSps, kPps);
  if (!f) return;
  Bytes sample;
  f->grey(sample);
  Read r = read_back(sample);
  CHECK(r.ok);
  if (!r.ok) return;
  CHECK_EQ(r.header.nal_type, 5);                         // IDR
  CHECK(r.header.type == h264::SliceType::I);
  CHECK_EQ(r.header.frame_num, 0);
  CHECK_EQ(r.header.idr_pic_id, 1);
  // Every macroblock: I_16x16 with DC prediction (mb_type 3), chroma DC (0), QP unchanged (0),
  // and a luma DC block with no coefficients (coeff_token "1").
  h264::BitReader bits(r.rbsp);
  bits.skip(r.header.header_bits);
  int good = 0;
  for (int i = 0; i < 3600; i++)
    if (bits.ue() == 3 && bits.ue() == 0 && bits.se() == 0 && bits.u(1) == 1) good++;
  CHECK_EQ(good, 3600);
  CHECK(bits.rbsp_trailing_bits() && bits.ok());
  CHECK(r.rbsp.size() > 3600 && r.rbsp.size() < 3600 + 10);  // 8 bits each, plus the header

  // The next IDR gets another idr_pic_id (two IDRs in a row must differ).
  f->grey(sample);
  CHECK_EQ(read_back(sample).header.idr_pic_id, 2);
}

TEST(filler_continues_the_numbering_of_the_real_stream) {
  // A "camera" makes frames (here: filler of its own); the filler sees them and goes on.
  auto camera = FillerFrames::make(kSps, kPps), f = FillerFrames::make(kSps, kPps);
  if (!camera || !f) return;
  Bytes frame, sample;
  camera->grey(frame);
  CHECK(f->saw(frame.data(), frame.size()));
  for (int i = 0; i < 5; i++) CHECK(camera->repeat(frame));  // frame_num 5
  CHECK(f->saw(frame.data(), frame.size()));
  CHECK(f->repeat(sample) && read_back(sample).header.frame_num == 6);

  // After a NON-reference picture frame_num does not count up (§7.4.3). A non-reference
  // P slice by hand (nal_ref_idc 0: no reference-marking field), frame_num 7, every macroblock skipped.
  const h264::Sps sps = parsed_sps(kSps);
  h264::BitWriter w;
  w.ue(0), w.ue(5), w.ue(0), w.u(sps.log2_max_frame_num, 7);
  if (sps.poc_type == 0) w.u(sps.log2_max_poc_lsb, 14);  // pic_order_cnt_lsb
  w.flag(true), w.ue(0), w.flag(false), w.se(0);
  if (parsed_pps(kPps).deblocking_filter_control_present) w.ue(1);
  w.ue(3600), w.rbsp_trailing_bits();
  Bytes body = h264::escape_rbsp(w.bytes().data(), w.bytes().size());
  frame = {0, 0, 0, uint8_t(body.size() + 1), 0x01};  // nal_ref_idc 0, type 1
  frame.insert(frame.end(), body.begin(), body.end());
  CHECK(read_back(frame).ok && read_back(frame).header.nal_ref_idc == 0);
  CHECK(f->saw(frame.data(), frame.size()));
  CHECK(f->repeat(sample) && read_back(sample).header.frame_num == 7);  // 7 again, not 8

  // The camera's second IDR has idr_pic_id 2: the filler's next one must differ.
  camera->grey(frame);
  CHECK(f->saw(frame.data(), frame.size()));
  f->grey(sample);
  CHECK_EQ(read_back(sample).header.idr_pic_id, 3);

  Bytes nothing = from_hex("00000002 0605");  // an SEI only: no slice
  CHECK(!f->saw(nothing.data(), nothing.size()));
}

TEST(filler_follows_picture_order_count_type_0_and_wraps) {
  h264::Sps s = parsed_sps(kSps);
  s.poc_type = 0;
  s.log2_max_poc_lsb = 4;    // pic_order_cnt_lsb has 4 bits: 0..15
  s.log2_max_frame_num = 4;  // frame_num too
  const Bytes sps = sps_unit(s);
  h264::Pps p = parsed_pps(kPps);
  p.deblocking_filter_control_present = true;
  p.redundant_pic_cnt_present = true;
  const Bytes pps = pps_unit(p);
  std::string error;
  auto f = FillerFrames::make(sps, pps, &error);
  CHECK_EQ(error, "");
  if (!f) return;
  Bytes sample;
  f->grey(sample);
  CHECK_EQ(read_back(sample, sps, pps).header.poc_lsb, 0);
  CHECK_EQ(read_back(sample, sps, pps).header.disable_deblocking_filter_idc, 1);
  std::string seen;
  for (int i = 0; i < 9; i++) {
    CHECK(f->repeat(sample));
    Read r = read_back(sample, sps, pps);
    seen += std::to_string(r.header.frame_num) + "/" + std::to_string(r.header.poc_lsb) + " ";
    CHECK_EQ(r.header.disable_deblocking_filter_idc, 1);
  }
  CHECK_EQ(seen, "1/2 2/4 3/6 4/8 5/10 6/12 7/14 8/0 9/2 ");  // lsb wraps at 16, frame_num would at 16
}

TEST(filler_refuses_streams_it_cannot_write_for) {
  std::string error;
  auto refused = [&](const Bytes& sps, const Bytes& pps, const char* expected) {
    CHECK(!FillerFrames::make(sps, pps, &error));
    if (error.find(expected) == std::string::npos) std::printf("      got: %s\n", error.c_str());
    CHECK(error.find(expected) != std::string::npos);
  };
  h264::Pps cabac = parsed_pps(kPps);
  cabac.cabac = true;
  refused(kSps, pps_unit(cabac), "CABAC");
  h264::Sps interlaced = parsed_sps(kSps);
  interlaced.frame_mbs_only = false;
  refused(sps_unit(interlaced), kPps, "interlaced");
  h264::Sps poc1 = parsed_sps(kSps);
  poc1.poc_type = 1;
  refused(sps_unit(poc1), kPps, "order count type 1");
  refused(Bytes{}, kPps, "unreadable");
}
