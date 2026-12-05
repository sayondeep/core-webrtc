// Step 27 — the H.264 analyzer: NAL units, emulation prevention, SPS, PPS,
// slice headers, access units, picture order.
//
// Independent references: four streams written by x264 through ffmpeg
// (tests/data/h264_*.h264) and what ffprobe reports about them (profile,
// level, size, the size and flags of every packet in decoding order, the
// picture types in display order). The commands that made them:
//   ffmpeg -f lavfi -i testsrc=size=320x180:rate=30 -frames:v 30 -pix_fmt yuv420p -c:v libx264
//          -profile:v baseline -level 3.0 -g 10 -qp 30 -x264-params ipratio=1:pbratio=1   (baseline)
//   ... size=320x240:rate=25 -frames:v 12 -profile:v main -g 12 -bf 2 -b_strategy 0 -qp 32 (same x264-params)
//   ... size=1920x1080 -frames:v 1 -profile:v high -qp 51
//   ... size=1920x1080 -frames:v 1 -pix_fmt yuv422p10le -profile:v high422 -qp 51

#include <string>
#include <vector>

#include "h264/access_unit.h"
#include "h264/bits.h"
#include "h264/nal.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::h264;

namespace {

Bytes file(const char* name) {
  std::string s = test_data(name);
  return Bytes(s.begin(), s.end());
}

std::string types_in_decoding_order(const Stream& s) {
  std::string t;
  for (const AccessUnit& au : s.units) t += au.idr ? "I" : slice_type_name(au.type);
  return t;
}

std::string types_in_display_order(const Stream& s) {
  std::string t(s.units.size(), '?');
  for (const AccessUnit& au : s.units)
    if (au.display_index >= 0 && size_t(au.display_index) < t.size())
      t[size_t(au.display_index)] = au.idr ? 'I' : slice_type_name(au.type)[0];
  return t;
}

// After a CABAC slice header the bits up to the next byte boundary must all be
// 1 (cabac_alignment_one_bit, §7.3.4). If any field of the header had been
// read with the wrong width, we would land somewhere random and see a 0 soon.
bool cabac_alignment_is_all_ones(const NalUnit& n, const SliceHeader& h) {
  Bytes rbsp = nal_rbsp(n);
  BitReader r(rbsp);
  r.skip(h.header_bits);
  while (!r.byte_aligned())
    if (!r.flag()) return false;
  return r.ok();
}

}  // namespace

// ---- NAL units ----------------------------------------------------------------------------------

TEST(h264_start_codes_cut_the_stream_into_units) {
  const Bytes s = {0xAA, 0xBB,                    // garbage before the first start code: ignored
                   0x00, 0x00, 0x00, 0x01, 0x67, 0x42,  // 4-byte start code
                   0x00, 0x00, 0x01, 0x68, 0xCE,        // 3-byte
                   0x00, 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84,  // extra zero byte (trailing_zero_8bits)
                   0x00, 0x00};                         // zeros at the very end
  auto n = split_annex_b(s.data(), s.size());
  CHECK_EQ(n.size(), 3u);
  CHECK_EQ(n[0].offset, 6u);
  CHECK_EQ(n[0].size, 2u);
  CHECK_EQ(n[0].start_code, 4);
  CHECK_EQ(n[0].type(), 7);
  CHECK_EQ(n[0].ref_idc(), 3);
  CHECK_EQ(n[1].start_code, 3);
  CHECK_EQ(n[1].size, 2u);  // 68 CE: the zeros after it belong to the next start code
  CHECK_EQ(n[2].type(), 5);
  CHECK_EQ(n[2].size, 3u);
  CHECK(split_annex_b(s.data(), 3).empty());
  CHECK(split_annex_b(nullptr, 0).empty());
  const Bytes header_fields = {0x00, 0x00, 0x01, 0x06, 0x05, 0x00, 0x00, 0x01, 0x41, 0x9A};
  n = split_annex_b(header_fields.data(), header_fields.size());
  CHECK_EQ(n[0].ref_idc(), 0);  // SEI: nobody refers to it
  CHECK_EQ(n[1].ref_idc(), 2);
  CHECK_EQ(n[1].type(), 1);
  CHECK(!n[1].forbidden_bit());
}

TEST(h264_emulation_prevention_is_removed_and_added) {
  // Every pattern a start code could hide in, and its escaped form.
  const Bytes rbsp = {0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x01, 0xFF, 0x00, 0x00,
                      0x02, 0xFF, 0x00, 0x00, 0x03, 0xFF, 0x00, 0x00, 0x04};
  const Bytes escaped = {0x00, 0x00, 0x03, 0x00, 0xFF, 0x00, 0x00, 0x03, 0x01, 0xFF, 0x00, 0x00,
                         0x03, 0x02, 0xFF, 0x00, 0x00, 0x03, 0x03, 0xFF, 0x00, 0x00, 0x04};  // 04: no escape
  // Long runs of zeros: one 03 after every second zero.
  const Bytes zeros = {0, 0, 0, 0, 0};
  CHECK(escape_rbsp(zeros.data(), zeros.size()) == (Bytes{0, 0, 3, 0, 0, 3, 0, 3}));
  CHECK(escape_rbsp(rbsp.data(), rbsp.size()) == escaped);
  size_t removed = 0;
  CHECK(unescape_rbsp(escaped.data(), escaped.size(), &removed) == rbsp);
  CHECK_EQ(removed, 4u);
  // A unit may not end with 00: a 03 is appended (cabac_zero_word style).
  const Bytes ends_zero = {0x12, 0x00};
  CHECK(escape_rbsp(ends_zero.data(), ends_zero.size()) == (Bytes{0x12, 0x00, 0x03}));

  // Random data with many zeros: escaping never leaves 00 00 00/01/02, and
  // unescaping gives the original back.
  unsigned seed = 5;
  for (int n = 0; n < 200; n++) {
    Bytes d(size_t(n % 50 + 1));
    for (auto& b : d) {
      seed = seed * 1103515245u + 12345u;
      b = (seed >> 16) % 3 ? 0 : uint8_t(seed >> 24) % 5;
    }
    Bytes e = escape_rbsp(d.data(), d.size());
    for (size_t i = 0; i + 2 < e.size(); i++) CHECK(!(e[i] == 0 && e[i + 1] == 0 && e[i + 2] <= 2));
    Bytes back = unescape_rbsp(e.data(), e.size());
    if (!back.empty() && back.size() == d.size() + 1 && back.back() == 3) back.pop_back();  // the appended 03
    CHECK(back == d);
  }
}

// ---- real streams -------------------------------------------------------------------------------

TEST(h264_baseline_stream_matches_ffprobe) {
  Bytes data = file("h264_baseline_320x180.h264");
  CHECK_EQ(data.size(), 11975u);
  Stream s = analyze(data.data(), data.size());
  CHECK(s.errors.empty());

  const Sps& sps = s.params.sps.at(0);
  CHECK_EQ(sps.profile_name(), std::string("Constrained Baseline"));
  CHECK_EQ(sps.level_name(), std::string("3.0"));
  CHECK_EQ(sps.profile_level_id(), std::string("42c01e"));
  CHECK_EQ(sps.width(), 320);
  CHECK_EQ(sps.height(), 180);
  CHECK_EQ(sps.coded_height(), 192);  // 12 macroblock rows; 6 crop units x 2 rows hidden
  CHECK_EQ(sps.crop_bottom, 6);
  CHECK_EQ(sps.poc_type, 2);
  CHECK(sps.frame_rate() == 30.0);
  CHECK(!s.params.pps.at(0).cabac);  // Baseline: CAVLC only

  // ffprobe -show_entries packet=size,flags, in decoding order.
  const size_t sizes[30] = {3081, 120, 150, 147, 164, 148, 135, 167, 142, 152, 2494, 119, 139, 148, 167,
                            142,  153, 156, 163, 148, 2494, 111, 120, 144, 138, 141, 135, 143, 153, 161};
  CHECK_EQ(s.units.size(), 30u);
  size_t total = 0;
  for (size_t i = 0; i < s.units.size() && i < 30; i++) {
    CHECK_EQ(s.units[i].size, sizes[i]);
    CHECK_EQ(s.units[i].idr, i % 10 == 0);  // ffprobe's K flag
    CHECK_EQ(s.units[i].qp, 30);            // -qp 30 with ipratio = pbratio = 1
    CHECK_EQ(s.units[i].display_index, int(i % 10));
    total += s.units[i].size;
  }
  CHECK_EQ(total, data.size());
  CHECK_EQ(types_in_decoding_order(s), std::string("IPPPPPPPPPIPPPPPPPPPIPPPPPPPPP"));
  // The keyframes carry the parameter sets, so a viewer can join there.
  CHECK_EQ(s.units[10].nals.size(), 3u);
  CHECK_EQ(s.units[10].nals[0].type(), int(kNalSps));
  CHECK_EQ(s.units[10].nals[1].type(), int(kNalPps));
}

TEST(h264_b_frames_arrive_out_of_order_and_poc_puts_them_back) {
  Bytes data = file("h264_main_bframes.h264");
  Stream s = analyze(data.data(), data.size());
  CHECK(s.errors.empty());
  const Sps& sps = s.params.sps.at(0);
  CHECK_EQ(sps.profile_name(), std::string("Main"));
  CHECK_EQ(sps.level_name(), std::string("1.3"));
  CHECK_EQ(sps.width(), 320);
  CHECK_EQ(sps.height(), 240);
  CHECK(sps.frame_rate() == 25.0);
  CHECK_EQ(sps.vui.max_num_reorder_frames, 2);
  CHECK(s.params.pps.at(0).cabac);

  const size_t sizes[12] = {2920, 220, 55, 24, 253, 49, 21, 229, 40, 36, 211, 36};
  CHECK_EQ(s.units.size(), 12u);
  for (size_t i = 0; i < s.units.size() && i < 12; i++) {
    CHECK_EQ(s.units[i].size, sizes[i]);
    CHECK_EQ(s.units[i].qp, 32);
  }
  // Sent: the P-frame before the two B-frames shown ahead of it.
  CHECK_EQ(types_in_decoding_order(s), std::string("IPBBPBBPBBPB"));
  // ffprobe -show_entries frame=pict_type (display order).
  CHECK_EQ(types_in_display_order(s), std::string("IBBPBBPBBPBP"));
  // I and P frames are always references. B-frames mostly are not
  // (nal_ref_idc 0: they may be dropped without harm), except where x264's
  // "B-pyramid" makes the middle B of a group a reference for its neighbours.
  int b_dropable = 0, b_referenced = 0;
  for (const AccessUnit& au : s.units) {
    if (au.type != SliceType::B) CHECK(au.first_slice.nal_ref_idc != 0);
    else (au.first_slice.nal_ref_idc == 0 ? b_dropable : b_referenced)++;
  }
  CHECK_EQ(b_dropable, 4);
  CHECK_EQ(b_referenced, 3);
}

TEST(h264_high_profile_1080p_is_1088_rows_cropped) {
  Bytes data = file("h264_high_1080p.h264");
  Stream s = analyze(data.data(), data.size());
  CHECK(s.errors.empty());
  const Sps& sps = s.params.sps.at(0);
  CHECK_EQ(sps.profile_name(), std::string("High"));
  CHECK_EQ(sps.level_name(), std::string("4.0"));
  CHECK_EQ(sps.profile_level_id(), std::string("640028"));
  CHECK_EQ(sps.chroma_format_idc, 1);
  CHECK_EQ(sps.bit_depth_luma, 8);
  CHECK_EQ(sps.coded_height(), 1088);
  CHECK_EQ(sps.crop_bottom, 4);  // 4 units x 2 rows (4:2:0)
  CHECK_EQ(sps.width(), 1920);
  CHECK_EQ(sps.height(), 1080);
  CHECK(s.params.pps.at(0).transform_8x8_mode);
  CHECK_EQ(s.units.size(), 1u);
  CHECK(s.units[0].idr);
}

TEST(h264_high_422_10_bit_crops_in_single_rows) {
  // 4:2:2 keeps full-height chroma, so a crop unit is ONE row: 8 units, not 4.
  Bytes data = file("h264_high422_10bit_1080p.h264");
  Stream s = analyze(data.data(), data.size());
  CHECK(s.errors.empty());
  const Sps& sps = s.params.sps.at(0);
  CHECK_EQ(sps.profile_name(), std::string("High 4:2:2"));
  CHECK_EQ(sps.chroma_format_idc, 2);
  CHECK_EQ(sps.bit_depth_luma, 10);
  CHECK_EQ(sps.bit_depth_chroma, 10);
  CHECK_EQ(sps.crop_bottom, 8);
  CHECK_EQ(sps.width(), 1920);
  CHECK_EQ(sps.height(), 1080);
}

TEST(h264_cabac_slice_headers_end_exactly_where_the_alignment_bits_begin) {
  int checked = 0;
  for (const char* name : {"h264_main_bframes.h264", "h264_high_1080p.h264", "h264_high422_10bit_1080p.h264"}) {
    Bytes data = file(name);
    Stream s = analyze(data.data(), data.size());
    for (const AccessUnit& au : s.units)
      for (const NalUnit& n : au.nals) {
        if (!n.is_slice()) continue;
        auto h = parse_slice_header(n, s.params);
        CHECK(h.has_value());
        if (h) CHECK(cabac_alignment_is_all_ones(n, *h));
        checked++;
      }
  }
  CHECK_EQ(checked, 14);
}

// ---- picture order count ------------------------------------------------------------------------

TEST(h264_poc_type_0_recovers_the_bits_that_were_not_sent) {
  // Only the low 4 bits of the POC travel (log2_max_poc_lsb = 4: 0..15);
  // the counter notices the wrap-around and keeps counting.
  Sps sps;
  sps.poc_type = 0, sps.log2_max_poc_lsb = 4;
  PocCounter poc;
  const int lsb[] = {0, 4, 8, 12, 0, 4, 2};  // the last one: a B-frame shown before its P
  const int expected[] = {0, 4, 8, 12, 16, 20, 18};
  for (int i = 0; i < 7; i++) {
    SliceHeader h;
    h.nal_type = i == 0 ? kNalIdr : kNalSlice;
    h.nal_ref_idc = i == 6 ? 0 : 2;
    h.poc_lsb = lsb[i];
    CHECK_EQ(poc.next(h, sps), expected[i]);
  }
}

TEST(h264_poc_type_2_follows_frame_num_across_its_wrap) {
  Sps sps;
  sps.poc_type = 2, sps.log2_max_frame_num = 4;  // frame_num 0..15
  PocCounter poc;
  int last = -1;
  for (int i = 0; i < 40; i++) {
    SliceHeader h;
    h.nal_type = i == 0 ? kNalIdr : kNalSlice;
    h.nal_ref_idc = 2;
    h.frame_num = i % 16;
    int p = poc.next(h, sps);
    CHECK_EQ(p, 2 * i);
    CHECK(p > last);
    last = p;
  }
  // A frame nobody refers to sits between two references (odd POC).
  SliceHeader nonref;
  nonref.nal_type = kNalSlice, nonref.nal_ref_idc = 0, nonref.frame_num = 40 % 16;
  CHECK_EQ(poc.next(nonref, sps), 79);
}

// ---- broken input -------------------------------------------------------------------------------

TEST(h264_cut_or_damaged_streams_give_errors_not_crashes) {
  Bytes data = file("h264_main_bframes.h264");
  // Every cut: the analyzer must survive and still list what it could read.
  for (size_t cut = 0; cut <= data.size(); cut += 7) {
    Stream s = analyze(data.data(), cut);
    CHECK(s.units.size() <= 12u);
  }
  // Random damage.
  unsigned seed = 11;
  int with_errors = 0;
  for (int n = 0; n < 300; n++) {
    Bytes d = data;
    for (int k = 0; k < 4; k++) {
      seed = seed * 1103515245u + 12345u;
      d[(seed >> 8) % d.size()] = uint8_t(seed >> 24);
    }
    Stream s = analyze(d.data(), d.size());
    with_errors += !s.errors.empty();
  }
  CHECK(with_errors > 0);
  // Slices without their parameter sets: reported, not guessed.
  Bytes base = file("h264_baseline_320x180.h264");
  Stream full = analyze(base.data(), base.size());
  size_t second = full.units[1].offset;
  Stream s = analyze(base.data() + second, base.size() - second);
  CHECK(!s.errors.empty());
  CHECK(s.errors[0].find("PPS 0, not seen") != std::string::npos);
  // A truncated SPS is refused.
  const NalUnit& sps_unit = full.units[0].nals[0];
  Bytes rbsp = nal_rbsp(sps_unit);
  std::string err;
  CHECK(!parse_sps(rbsp.data(), 5, &err).has_value());
  CHECK(!err.empty());
}
