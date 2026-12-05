#include "h264/pcm_encoder.h"

#include <cstring>

#include "h264/bits.h"
#include "h264/nal.h"

namespace wr::h264 {

// ---- parameter sets ---------------------------------------------------------

Bytes write_sps(const Sps& s) {
  // §7.3.2.1.1, field by field, as parse_sps() reads them.
  BitWriter w;
  w.u(8, uint32_t(s.profile_idc));
  w.u(8, s.constraint_flags);
  w.u(8, uint32_t(s.level_idc));
  w.ue(uint32_t(s.id));
  w.ue(uint32_t(s.log2_max_frame_num - 4));
  w.ue(uint32_t(s.poc_type));
  if (s.poc_type == 0) w.ue(uint32_t(s.log2_max_poc_lsb - 4));
  w.ue(uint32_t(s.max_num_ref_frames));
  w.flag(s.gaps_in_frame_num_allowed);
  w.ue(uint32_t(s.width_in_mbs - 1));
  w.ue(uint32_t(s.height_in_map_units - 1));
  w.flag(s.frame_mbs_only);
  if (!s.frame_mbs_only) w.flag(s.mb_adaptive_frame_field);
  w.flag(s.direct_8x8_inference);
  const bool crop = s.crop_left || s.crop_right || s.crop_top || s.crop_bottom;
  w.flag(crop);
  if (crop) {
    w.ue(uint32_t(s.crop_left)), w.ue(uint32_t(s.crop_right));
    w.ue(uint32_t(s.crop_top)), w.ue(uint32_t(s.crop_bottom));
  }
  w.flag(s.vui_present);
  if (s.vui_present) {
    const Vui& v = s.vui;  // Annex E.1.1
    w.flag(v.aspect_ratio_info);
    if (v.aspect_ratio_info) {
      w.u(8, uint32_t(v.aspect_ratio_idc));
      if (v.aspect_ratio_idc == 255) w.u(16, uint32_t(v.sar_width)), w.u(16, uint32_t(v.sar_height));
    }
    w.flag(false);  // overscan_info_present
    w.flag(v.video_signal_type);
    if (v.video_signal_type) {
      w.u(3, uint32_t(v.video_format));
      w.flag(v.full_range);
      w.flag(true);  // colour_description_present
      w.u(8, uint32_t(v.colour_primaries)), w.u(8, uint32_t(v.transfer_characteristics));
      w.u(8, uint32_t(v.matrix_coefficients));
    }
    w.flag(false);  // chroma_loc_info_present
    w.flag(v.timing_info);
    if (v.timing_info) {
      w.u(32, v.num_units_in_tick);
      w.u(32, v.time_scale);
      w.flag(v.fixed_frame_rate);
    }
    w.flag(false), w.flag(false);  // no NAL / VCL HRD parameters
    w.flag(false);                 // pic_struct_present
    w.flag(v.bitstream_restriction);
    if (v.bitstream_restriction) {
      w.flag(true);  // motion_vectors_over_pic_boundaries
      w.ue(0), w.ue(0);  // max_bytes_per_pic_denom, max_bits_per_mb_denom: no limit
      w.ue(16), w.ue(16);  // log2_max_mv_length horizontal / vertical (the defaults)
      w.ue(uint32_t(v.max_num_reorder_frames));
      w.ue(uint32_t(v.max_dec_frame_buffering));
    }
  }
  w.rbsp_trailing_bits();
  return w.bytes();
}

Bytes write_pps(const Pps& p) {
  BitWriter w;  // §7.3.2.2, without the High-profile tail
  w.ue(uint32_t(p.id));
  w.ue(uint32_t(p.sps_id));
  w.flag(p.cabac);
  w.flag(p.bottom_field_pic_order_in_frame_present);
  w.ue(0);  // one slice group (no FMO)
  w.ue(uint32_t(p.num_ref_idx_l0_default - 1));
  w.ue(uint32_t(p.num_ref_idx_l1_default - 1));
  w.flag(p.weighted_pred);
  w.u(2, uint32_t(p.weighted_bipred_idc));
  w.se(p.pic_init_qp - 26);
  w.se(p.pic_init_qs - 26);
  w.se(p.chroma_qp_index_offset);
  w.flag(p.deblocking_filter_control_present);
  w.flag(p.constrained_intra_pred);
  w.flag(p.redundant_pic_cnt_present);
  w.rbsp_trailing_bits();
  return w.bytes();
}

Bytes annex_b_unit(int ref_idc, int type, const Bytes& rbsp) {
  Bytes out = {0, 0, 0, 1, uint8_t((ref_idc & 3) << 5 | (type & 0x1f))};
  Bytes escaped = escape_rbsp(rbsp.data(), rbsp.size());
  out.insert(out.end(), escaped.begin(), escaped.end());
  return out;
}

// ---- levels -----------------------------------------------------------------

int level_for(int width, int height, double fps) {
  // Table A-1: level, max macroblocks per second, max frame size in
  // macroblocks, max bitrate (kbit/s, video layer; the whole stream may use
  // 1.2 times that in Baseline, Table A-1 note / A.3.1).
  struct L {
    int idc;
    long mbps, fs, br;
  };
  static const L kLevels[] = {
      {10, 1485, 99, 64},          {11, 3000, 396, 192},        {12, 6000, 396, 384},
      {13, 11880, 396, 768},       {20, 11880, 396, 2000},      {21, 19800, 792, 4000},
      {22, 20250, 1620, 4000},     {30, 40500, 1620, 10000},    {31, 108000, 3600, 14000},
      {32, 216000, 5120, 20000},   {40, 245760, 8192, 20000},   {41, 245760, 8192, 50000},
      {42, 522240, 8704, 50000},   {50, 589824, 22080, 135000}, {51, 983040, 36864, 240000},
      {52, 2073600, 36864, 240000},
  };
  const long mbs = long((width + 15) / 16) * long((height + 15) / 16);
  const double mb_rate = double(mbs) * fps;
  // Worst case: every macroblock I_PCM, 384 bytes + its mb_type and padding.
  const double bits_per_second = double(mbs) * (384 + 2) * 8 * fps;
  for (const L& l : kLevels) {
    // Each dimension is also limited: at most sqrt(8 * MaxFS) macroblocks (A.3.1 f/g).
    const long wmb = (width + 15) / 16, hmb = (height + 15) / 16;
    if (wmb * wmb > 8 * l.fs || hmb * hmb > 8 * l.fs) continue;
    if (mbs <= l.fs && mb_rate <= double(l.mbps) && bits_per_second <= double(l.br) * 1200) return l.idc;
  }
  return 0;
}

// ---- the encoder ------------------------------------------------------------

PcmEncoder::PcmEncoder(const EncoderConfig& c) : config_(c) {
  if (c.width <= 0 || c.height <= 0 || c.width % 2 || c.height % 2 || c.width > 16384 || c.height > 16384) {
    error_ = "width and height must be even, 2..16384";
    return;
  }
  if (c.fps_num <= 0 || c.fps_den <= 0 || c.keyframe_interval < 1) {
    error_ = "frame rate and keyframe interval must be positive";
    return;
  }
  const double fps = double(c.fps_num) / c.fps_den;
  const int level = level_for(c.width, c.height, fps);

  sps_.profile_idc = 66;           // Baseline ...
  sps_.constraint_flags = 0xC0;    // ... set0 + set1 = Constrained Baseline: every WebRTC decoder
  sps_.level_idc = level ? level : 52;  // no level is big enough: claim the largest
  sps_.id = 0;
  sps_.log2_max_frame_num = 4;     // frame_num counts 0..15 and wraps
  sps_.poc_type = 2;               // display order = decoding order: no B-frames
  sps_.max_num_ref_frames = 1;     // a P-frame only looks at the frame before
  sps_.width_in_mbs = (c.width + 15) / 16;
  sps_.height_in_map_units = (c.height + 15) / 16;
  sps_.frame_mbs_only = true;
  sps_.direct_8x8_inference = true;
  sps_.crop_right = (sps_.coded_width() - c.width) / 2;  // crop units of 2 pixels (4:2:0)
  sps_.crop_bottom = (sps_.coded_height() - c.height) / 2;
  sps_.vui_present = true;
  // Frame rate: a frame is 2 ticks (H.264 counts fields).
  sps_.vui.timing_info = true;
  sps_.vui.num_units_in_tick = uint32_t(c.fps_den);
  sps_.vui.time_scale = uint32_t(2 * c.fps_num);
  sps_.vui.fixed_frame_rate = true;
  // "No frame is ever held back": a decoder may show each frame at once.
  // (libwebrtc adds exactly this to every SPS it sends, for latency.)
  sps_.vui.bitstream_restriction = true;
  sps_.vui.max_num_reorder_frames = 0;
  sps_.vui.max_dec_frame_buffering = 1;

  pps_.id = 0, pps_.sps_id = 0;
  pps_.cabac = false;
  pps_.pic_init_qp = 26;  // unused by I_PCM, but skipped blocks inherit it
  pps_.deblocking_filter_control_present = true;  // so slices may switch the filter off

  sps_unit_ = annex_b_unit(3, kNalSps, write_sps(sps_));
  pps_unit_ = annex_b_unit(3, kNalPps, write_pps(pps_));
}

bool PcmEncoder::unchanged(const Picture& pic, int mbx, int mby) const {
  // Exactly equal to the same 16x16 area of the previous picture (and its
  // 8x8 chroma), compared on the padded samples the decoder will have.
  const int W = sps_.coded_width(), cw = W / 2;
  for (int r = 0; r < 16; r++) {
    int y = mby * 16 + r < pic.height ? mby * 16 + r : pic.height - 1;
    for (int c = 0; c < 16; c++) {
      int x = mbx * 16 + c < pic.width ? mbx * 16 + c : pic.width - 1;
      if (pic.y[size_t(y) * size_t(pic.stride_y) + size_t(x)] != prev_y_[size_t(mby * 16 + r) * size_t(W) + size_t(mbx * 16 + c)])
        return false;
    }
  }
  for (int r = 0; r < 8; r++) {
    int y = mby * 8 + r < pic.height / 2 ? mby * 8 + r : pic.height / 2 - 1;
    for (int c = 0; c < 8; c++) {
      int x = mbx * 8 + c < pic.width / 2 ? mbx * 8 + c : pic.width / 2 - 1;
      size_t src = size_t(y) * size_t(pic.stride_uv) + size_t(x), dst = size_t(mby * 8 + r) * size_t(cw) + size_t(mbx * 8 + c);
      if (pic.u[src] != prev_u_[dst] || pic.v[src] != prev_v_[dst]) return false;
    }
  }
  return true;
}

void PcmEncoder::remember(const Picture& pic) {
  // The decoder's picture, padded to whole macroblocks by repeating the last
  // row / column (what an I_PCM macroblock past the edge carries).
  const int W = sps_.coded_width(), H = sps_.coded_height();
  prev_y_.resize(size_t(W) * size_t(H));
  prev_u_.resize(size_t(W / 2) * size_t(H / 2));
  prev_v_.resize(prev_u_.size());
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      prev_y_[size_t(y) * size_t(W) + size_t(x)] =
          pic.y[size_t(y < pic.height ? y : pic.height - 1) * size_t(pic.stride_y) + size_t(x < pic.width ? x : pic.width - 1)];
  for (int y = 0; y < H / 2; y++)
    for (int x = 0; x < W / 2; x++) {
      size_t src = size_t(y < pic.height / 2 ? y : pic.height / 2 - 1) * size_t(pic.stride_uv) +
                   size_t(x < pic.width / 2 ? x : pic.width / 2 - 1);
      prev_u_[size_t(y) * size_t(W / 2) + size_t(x)] = pic.u[src];
      prev_v_[size_t(y) * size_t(W / 2) + size_t(x)] = pic.v[src];
    }
}

Bytes PcmEncoder::encode(const Picture& pic, bool force_keyframe) {
  Bytes out;
  if (!ok() || pic.width != config_.width || pic.height != config_.height) return out;
  const bool idr = force_keyframe || frames_since_idr_ < 0 || frames_since_idr_ + 1 >= config_.keyframe_interval;
  frames_since_idr_ = idr ? 0 : frames_since_idr_ + 1;
  const int cols = sps_.width_in_mbs, rows = sps_.height_in_map_units;

  last_ = FrameInfo{};
  last_.idr = idr;
  last_.macroblocks = cols * rows;

  BitWriter w;
  // ---- slice header (§7.3.3) ----
  w.ue(0);                // first_mb_in_slice: one slice for the whole picture
  w.ue(idr ? 7 : 5);      // slice_type: I or P, +5 = "all slices of this picture"
  w.ue(0);                // pic_parameter_set_id
  w.u(sps_.log2_max_frame_num, uint32_t(frames_since_idr_ % (1 << sps_.log2_max_frame_num)));  // frame_num
  if (idr) w.ue(uint32_t(idr_pic_id_));  // two IDRs in a row must differ: alternate 0 / 1
  // pic_order_cnt_type 2: nothing to send.
  if (!idr) {
    w.flag(false);  // num_ref_idx_active_override_flag: the PPS's 1 reference
    w.flag(false);  // ref_pic_list_modification_flag_l0
  }
  // dec_ref_pic_marking (we are a reference: nal_ref_idc != 0)
  if (idr) {
    w.flag(false);  // no_output_of_prior_pics
    w.flag(false);  // long_term_reference_flag
  } else {
    w.flag(false);  // adaptive_ref_pic_marking_mode_flag: sliding window
  }
  w.se(0);  // slice_qp_delta
  w.ue(1);  // disable_deblocking_filter_idc = 1: filter off, pixels stay exact

  // ---- slice data (§7.3.4, CAVLC) ----
  auto write_pcm = [&](int mbx, int mby) {
    w.ue(idr ? 25 : 30);  // mb_type I_PCM (in a P slice the intra types start at 5)
    while (!w.byte_aligned()) w.u(1, 0);  // pcm_alignment_zero_bit
    for (int r = 0; r < 16; r++) {
      int y = mby * 16 + r < pic.height ? mby * 16 + r : pic.height - 1;
      for (int c = 0; c < 16; c++) {
        int x = mbx * 16 + c < pic.width ? mbx * 16 + c : pic.width - 1;
        w.u(8, pic.y[size_t(y) * size_t(pic.stride_y) + size_t(x)]);
      }
    }
    for (const uint8_t* plane : {pic.u, pic.v})
      for (int r = 0; r < 8; r++) {
        int y = mby * 8 + r < pic.height / 2 ? mby * 8 + r : pic.height / 2 - 1;
        for (int c = 0; c < 8; c++) {
          int x = mbx * 8 + c < pic.width / 2 ? mbx * 8 + c : pic.width / 2 - 1;
          w.u(8, plane[size_t(y) * size_t(pic.stride_uv) + size_t(x)]);
        }
      }
    last_.coded++;
  };

  if (idr) {
    for (int mby = 0; mby < rows; mby++)
      for (int mbx = 0; mbx < cols; mbx++) write_pcm(mbx, mby);
  } else {
    // mb_skip_run before every coded macroblock; one more run at the end if
    // the last macroblocks are skipped. A skipped macroblock in a P slice
    // ("P_Skip") copies the previous frame at its predicted motion vector,
    // which is 0 here: every neighbour is I_PCM (no vector) or skipped (0).
    uint32_t run = 0;
    for (int mby = 0; mby < rows; mby++)
      for (int mbx = 0; mbx < cols; mbx++) {
        if (config_.skip_unchanged && unchanged(pic, mbx, mby)) {
          run++;
          last_.skipped++;
          continue;
        }
        w.ue(run);
        run = 0;
        write_pcm(mbx, mby);
      }
    if (run) w.ue(run);
  }
  w.rbsp_trailing_bits();

  if (idr) {
    out = sps_unit_;
    out.insert(out.end(), pps_unit_.begin(), pps_unit_.end());
    idr_pic_id_ ^= 1;
  }
  Bytes slice = annex_b_unit(idr ? 3 : 2, idr ? kNalIdr : kNalSlice, w.bytes());
  out.insert(out.end(), slice.begin(), slice.end());
  remember(pic);
  last_.bytes = out.size();
  return out;
}

}  // namespace wr::h264
