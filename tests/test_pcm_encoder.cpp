// Step 28 — our own H.264 encoder: SPS/PPS writers, I_PCM macroblocks,
// P-frames of skipped macroblocks.
//
// The independent check is ffmpeg's decoder: during development every stream
// below decoded to byte-identical frames (ffmpeg -i out.h264 -f rawvideo ... |
// cmp), with no warnings. The board has no ffmpeg, so here a small decoder,
// written separately from the encoder and reading through Step 27's parser,
// rebuilds the frames: it knows only the syntax (§7.3.4, §7.3.5), not the encoder.

#include <string>
#include <vector>

#include "h264/access_unit.h"
#include "h264/bits.h"
#include "h264/pcm_encoder.h"
#include "test.h"
#include "video/pattern.h"

using namespace wr;
using namespace wr::h264;

namespace {

Picture as_picture(const video::Frame& f) { return {f.width, f.height, f.y.data(), f.u.data(), f.v.data(), f.width, f.cw()}; }

// Decodes streams made only of I_PCM and P_Skip macroblocks.
struct MiniDecoder {
  int W = 0, H = 0;  // whole macroblocks
  Bytes y, u, v;
  std::string error;

  bool slice(const NalUnit& n, const ParameterSets& ps) {
    auto h = parse_slice_header(n, ps, &error);
    if (!h) return false;
    const Sps& sps = ps.sps.at(ps.pps.at(h->pps_id).sps_id);
    if (W == 0) {
      W = sps.coded_width(), H = sps.coded_height();
      y.assign(size_t(W) * size_t(H), 0);
      u.assign(size_t(W / 2) * size_t(H / 2), 0);
      v.assign(u.size(), 0);
    }
    Bytes rbsp = nal_rbsp(n);
    BitReader r(rbsp);
    r.skip(h->header_bits);
    const int total = sps.width_in_mbs * sps.height_in_map_units;
    const bool p = h->type == SliceType::P;
    for (int mb = h->first_mb; mb < total;) {
      if (p) {
        uint32_t run = r.ue();  // skipped: keep the previous frame's samples (vector 0)
        mb += int(run);
        if (mb >= total) break;
      }
      if (r.ue() != (p ? 30u : 25u)) return error = "not I_PCM", false;
      while (!r.byte_aligned())
        if (r.flag()) return error = "pcm_alignment_zero_bit is 1", false;
      const int mbx = mb % sps.width_in_mbs, mby = mb / sps.width_in_mbs;
      for (int i = 0; i < 256; i++) y[size_t(mby * 16 + i / 16) * size_t(W) + size_t(mbx * 16 + i % 16)] = uint8_t(r.u(8));
      for (Bytes* c : {&u, &v})
        for (int i = 0; i < 64; i++) (*c)[size_t(mby * 8 + i / 8) * size_t(W / 2) + size_t(mbx * 8 + i % 8)] = uint8_t(r.u(8));
      mb++;
    }
    if (!r.rbsp_trailing_bits()) return error = "no trailing bits where the slice should end", false;
    return true;
  }

  // The visible (cropped) picture equals `f`?
  bool matches(const video::Frame& f) const {
    for (int yy = 0; yy < f.height; yy++)
      for (int x = 0; x < f.width; x++)
        if (y[size_t(yy) * size_t(W) + size_t(x)] != f.Y(x, yy)) return false;
    for (int yy = 0; yy < f.ch(); yy++)
      for (int x = 0; x < f.cw(); x++)
        if (u[size_t(yy) * size_t(W / 2) + size_t(x)] != f.U(x, yy) || v[size_t(yy) * size_t(W / 2) + size_t(x)] != f.V(x, yy))
          return false;
    return true;
  }
};

// Encode `frames`, parse the stream with Step 27, decode, compare every frame.
bool round_trip(const std::vector<video::Frame>& frames, EncoderConfig cfg, Stream* out_stream = nullptr,
                Bytes* out_bytes = nullptr) {
  cfg.width = frames[0].width, cfg.height = frames[0].height;
  PcmEncoder enc(cfg);
  if (!enc.ok()) return false;
  Bytes stream;
  for (const auto& f : frames) {
    Bytes au = enc.encode(as_picture(f));
    stream.insert(stream.end(), au.begin(), au.end());
  }
  Stream s = analyze(stream.data(), stream.size());
  if (!s.errors.empty() || s.units.size() != frames.size()) return false;
  MiniDecoder d;
  for (size_t i = 0; i < frames.size(); i++) {
    for (const NalUnit& n : s.units[i].nals)
      if (n.is_slice() && !d.slice(n, s.params)) return false;
    if (!d.matches(frames[i])) return false;
  }
  if (out_bytes) *out_bytes = stream;
  if (out_stream) *out_stream = s;
  return true;
}

std::vector<video::Frame> pattern(int w, int h, int n) {
  std::vector<video::Frame> v;
  for (int i = 0; i < n; i++) v.push_back(video::test_pattern(w, h, i));
  return v;
}

}  // namespace

TEST(pcm_sps_and_pps_writers_are_the_parsers_in_reverse) {
  Sps s;
  s.profile_idc = 66, s.constraint_flags = 0xC0, s.level_idc = 31, s.id = 3;
  s.log2_max_frame_num = 9, s.poc_type = 0, s.log2_max_poc_lsb = 7, s.max_num_ref_frames = 2;
  s.width_in_mbs = 80, s.height_in_map_units = 45, s.crop_right = 3, s.crop_bottom = 1;
  s.vui_present = true;
  s.vui.timing_info = true, s.vui.num_units_in_tick = 1001, s.vui.time_scale = 60000, s.vui.fixed_frame_rate = true;
  s.vui.video_signal_type = true, s.vui.full_range = true, s.vui.colour_primaries = 1;
  s.vui.transfer_characteristics = 1, s.vui.matrix_coefficients = 1;
  s.vui.bitstream_restriction = true, s.vui.max_num_reorder_frames = 0, s.vui.max_dec_frame_buffering = 2;
  auto back = parse_sps(write_sps(s));
  CHECK(back.has_value());
  if (back) {
    CHECK_EQ(back->profile_level_id(), std::string("42c01f"));
    CHECK_EQ(back->id, 3);
    CHECK_EQ(back->log2_max_frame_num, 9);
    CHECK_EQ(back->log2_max_poc_lsb, 7);
    CHECK_EQ(back->max_num_ref_frames, 2);
    CHECK_EQ(back->width(), 1280 - 6);
    CHECK_EQ(back->height(), 720 - 2);
    CHECK(back->frame_rate() > 29.97 && back->frame_rate() < 29.98);  // 60000 / (2 x 1001)
    CHECK(back->vui.full_range);
    CHECK_EQ(back->vui.max_num_reorder_frames, 0);
    CHECK_EQ(back->vui.max_dec_frame_buffering, 2);
  }
  Pps p;
  p.id = 5, p.sps_id = 3, p.pic_init_qp = 31, p.chroma_qp_index_offset = -2, p.num_ref_idx_l0_default = 2;
  p.deblocking_filter_control_present = true;
  auto pb = parse_pps(write_pps(p));
  CHECK(pb.has_value());
  if (pb) {
    CHECK_EQ(pb->id, 5);
    CHECK_EQ(pb->sps_id, 3);
    CHECK(!pb->cabac);
    CHECK_EQ(pb->pic_init_qp, 31);
    CHECK_EQ(pb->chroma_qp_index_offset, -2);
    CHECK_EQ(pb->num_ref_idx_l0_default, 2);
    CHECK(pb->deblocking_filter_control_present);
  }
}

TEST(pcm_level_is_set_by_the_bitrate_of_raw_video) {
  // 320x180 at 30: 240 macroblocks x 386 bytes x 8 x 30 = 22.2 Mbit/s;
  // Baseline may use 1.2 x MaxBR: level 3.2 (20 000 kbit/s x 1.2 = 24 Mbit/s).
  CHECK_EQ(level_for(320, 180, 30), 32);
  CHECK_EQ(level_for(640, 360, 30), 50);   // 85 Mbit/s: the level of 4K streams
  CHECK_EQ(level_for(16, 16, 30), 11);
  CHECK_EQ(level_for(1920, 1080, 30), 0);  // 756 Mbit/s: no level allows it
  // ... unless slow enough: at 1 frame/s 25.2 Mbit/s, just over 4.0's 24, so 4.1.
  CHECK_EQ(level_for(1920, 1080, 1), 41);
}

TEST(pcm_stream_has_the_structure_of_a_real_one) {
  EncoderConfig cfg;
  cfg.keyframe_interval = 10;
  Stream s;
  CHECK(round_trip(pattern(96, 64, 25), cfg, &s));
  CHECK_EQ(s.units.size(), 25u);
  const Sps& sps = s.params.sps.at(0);
  CHECK_EQ(sps.profile_name(), std::string("Constrained Baseline"));
  CHECK_EQ(sps.width(), 96);
  CHECK_EQ(sps.height(), 64);
  CHECK(sps.frame_rate() == 30.0);
  CHECK_EQ(sps.poc_type, 2);
  CHECK_EQ(sps.vui.max_num_reorder_frames, 0);
  CHECK(!s.params.pps.at(0).cabac);
  for (size_t i = 0; i < s.units.size(); i++) {
    const AccessUnit& au = s.units[i];
    CHECK_EQ(au.idr, i % 10 == 0);
    CHECK_EQ(au.nals.size(), au.idr ? 3u : 1u);  // SPS PPS IDR, or one P slice
    CHECK_EQ(au.first_slice.frame_num, int(i % 10));
    CHECK_EQ(au.display_index, int(i % 10));
    CHECK_EQ(au.first_slice.disable_deblocking_filter_idc, 1);
  }
}

TEST(pcm_decodes_back_to_the_exact_pixels) {
  EncoderConfig cfg;
  CHECK(round_trip(pattern(320, 180, 8), cfg));           // crop: 192 -> 180 rows
  CHECK(round_trip(pattern(200, 120, 6), cfg));           // crop on the right too
  cfg.skip_unchanged = false;
  CHECK(round_trip(pattern(160, 96, 4), cfg));            // every block I_PCM
  // Noise: every macroblock changes, nothing is skipped.
  std::vector<video::Frame> noise;
  unsigned seed = 3;
  for (int i = 0; i < 4; i++) {
    video::Frame f = video::Frame::make(64, 48);
    for (Bytes* p : {&f.y, &f.u, &f.v})
      for (auto& b : *p) {
        seed = seed * 1103515245u + 12345u;
        b = uint8_t(seed >> 16);
      }
    noise.push_back(f);
  }
  cfg.skip_unchanged = true;
  CHECK(round_trip(noise, cfg));
}

TEST(pcm_raw_zeros_need_emulation_prevention) {
  // A black-as-zero picture: 384 zero bytes per macroblock would be full of
  // 00 00 00 (a start code pattern) without the inserted 03s.
  video::Frame f = video::Frame::make(64, 32);
  for (Bytes* p : {&f.y, &f.u, &f.v}) p->assign(p->size(), 0);
  Bytes bytes;
  CHECK(round_trip({f}, EncoderConfig{}, nullptr, &bytes));
  int threes = 0;
  for (size_t i = 0; i + 2 < bytes.size(); i++) threes += bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 3;
  CHECK(threes > 8 * 384 / 3 - 10);  // one 03 after every two zeros, roughly
}

TEST(pcm_unchanged_frames_cost_a_few_bytes) {
  EncoderConfig cfg;
  cfg.width = 320, cfg.height = 180;
  PcmEncoder enc(cfg);
  video::Frame f = video::test_pattern(320, 180, 0);
  Bytes first = enc.encode(as_picture(f));
  CHECK(enc.last().idr);
  CHECK(first.size() > 240u * 384u);
  Bytes still = enc.encode(as_picture(f));
  CHECK(!enc.last().idr);
  CHECK_EQ(enc.last().skipped, 240);
  CHECK(still.size() < 16u);  // start code, header byte, slice header, one skip run
  // Many frames: frame_num wraps at 16, two IDRs in a row differ in idr_pic_id.
  std::vector<video::Frame> same(40, f);
  EncoderConfig wrap;
  wrap.keyframe_interval = 20;
  CHECK(round_trip(same, wrap));
  wrap.keyframe_interval = 1;
  Stream s;
  CHECK(round_trip(pattern(32, 32, 3), wrap, &s));
  CHECK(s.units[0].first_slice.idr_pic_id != s.units[1].first_slice.idr_pic_id);
}

TEST(pcm_encoder_refuses_what_it_cannot_encode) {
  EncoderConfig c;
  c.width = 101, c.height = 50;  // odd: 4:2:0 cropping works in steps of 2
  CHECK(!PcmEncoder(c).ok());
  c.width = 0;
  CHECK(!PcmEncoder(c).ok());
  c.width = 100, c.keyframe_interval = 0;
  CHECK(!PcmEncoder(c).ok());
}
