#include "h264/sps.h"

#include <cstdio>

#include "h264/bits.h"

namespace wr::h264 {

namespace {

// scaling_list() (§7.3.2.1.1.1): read only to get past it. A list of
// delta_scale values, ended early when a delta makes the next scale 0.
void skip_scaling_list(BitReader& r, int size) {
  int last = 8, next = 8;
  for (int j = 0; j < size && r.ok(); j++) {
    if (next != 0) {
      int delta = r.se();
      next = (last + delta + 256) % 256;
    }
    last = next == 0 ? last : next;
  }
}

// hrd_parameters() (§E.1.2): the decoder's buffer model; read past.
void skip_hrd(BitReader& r) {
  uint32_t cpb_cnt = r.ue() + 1;
  if (cpb_cnt > 32) {
    r.skip(r.bits_left() + 1);  // out of range: corrupt; force the error
    return;
  }
  r.u(4), r.u(4);  // bit_rate_scale, cpb_size_scale
  for (uint32_t i = 0; i < cpb_cnt && r.ok(); i++) r.ue(), r.ue(), r.flag();
  r.u(5), r.u(5), r.u(5), r.u(5);  // delay and time-offset lengths
}

void parse_vui(BitReader& r, Vui& v) {
  v.aspect_ratio_info = r.flag();
  if (v.aspect_ratio_info) {
    v.aspect_ratio_idc = int(r.u(8));
    if (v.aspect_ratio_idc == 255) v.sar_width = int(r.u(16)), v.sar_height = int(r.u(16));
  }
  if (r.flag()) r.flag();  // overscan_info_present -> overscan_appropriate
  v.video_signal_type = r.flag();
  if (v.video_signal_type) {
    v.video_format = int(r.u(3));
    v.full_range = r.flag();
    if (r.flag()) {  // colour_description_present
      v.colour_primaries = int(r.u(8));
      v.transfer_characteristics = int(r.u(8));
      v.matrix_coefficients = int(r.u(8));
    }
  }
  if (r.flag()) r.ue(), r.ue();  // chroma_loc_info: top and bottom field sample positions
  v.timing_info = r.flag();
  if (v.timing_info) {
    v.num_units_in_tick = r.u(32);
    v.time_scale = r.u(32);
    v.fixed_frame_rate = r.flag();
  }
  v.nal_hrd = r.flag();
  if (v.nal_hrd) skip_hrd(r);
  v.vcl_hrd = r.flag();
  if (v.vcl_hrd) skip_hrd(r);
  if (v.nal_hrd || v.vcl_hrd) r.flag();  // low_delay_hrd
  r.flag();                              // pic_struct_present
  v.bitstream_restriction = r.flag();
  if (v.bitstream_restriction) {
    r.flag();                    // motion_vectors_over_pic_boundaries
    r.ue(), r.ue(), r.ue(), r.ue();  // max_bytes_per_pic, max_bits_per_mb, log2 max mv length h, v
    v.max_num_reorder_frames = int(r.ue());
    v.max_dec_frame_buffering = int(r.ue());
  }
}

bool is_high_family(int p) {
  // Profiles whose SPS carries chroma_format_idc and the rest (§7.3.2.1.1).
  for (int h : {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135})
    if (p == h) return true;
  return false;
}

}  // namespace

std::optional<Sps> parse_sps(const uint8_t* rbsp, size_t size, std::string* error) {
  auto fail = [&](const std::string& why) -> std::optional<Sps> {
    if (error) *error = why;
    return std::nullopt;
  };
  BitReader r(rbsp, size);
  Sps s;
  s.profile_idc = int(r.u(8));
  s.constraint_flags = uint8_t(r.u(8));
  s.level_idc = int(r.u(8));
  uint32_t id = r.ue();
  if (id > 31) return fail("seq_parameter_set_id above 31");
  s.id = int(id);

  if (is_high_family(s.profile_idc)) {
    s.chroma_format_idc = int(r.ue());
    if (s.chroma_format_idc > 3) return fail("chroma_format_idc above 3");
    if (s.chroma_format_idc == 3) s.separate_colour_plane = r.flag();
    s.bit_depth_luma = 8 + int(r.ue());
    s.bit_depth_chroma = 8 + int(r.ue());
    if (s.bit_depth_luma > 14 || s.bit_depth_chroma > 14) return fail("bit depth above 14");
    s.transform_bypass = r.flag();
    s.scaling_matrix_present = r.flag();
    if (s.scaling_matrix_present) {
      int lists = s.chroma_format_idc != 3 ? 8 : 12;  // six 4x4, then two or six 8x8
      for (int i = 0; i < lists && r.ok(); i++)
        if (r.flag()) skip_scaling_list(r, i < 6 ? 16 : 64);
    }
  }

  uint32_t lmfn = r.ue();
  if (lmfn > 12) return fail("log2_max_frame_num_minus4 above 12");
  s.log2_max_frame_num = int(lmfn) + 4;
  uint32_t poc = r.ue();
  if (poc > 2) return fail("pic_order_cnt_type above 2");
  s.poc_type = int(poc);
  if (s.poc_type == 0) {
    uint32_t l = r.ue();
    if (l > 12) return fail("log2_max_pic_order_cnt_lsb_minus4 above 12");
    s.log2_max_poc_lsb = int(l) + 4;
  } else if (s.poc_type == 1) {
    s.delta_pic_order_always_zero = r.flag();
    s.offset_for_non_ref_pic = r.se();
    s.offset_for_top_to_bottom_field = r.se();
    uint32_t n = r.ue();
    if (n > 255) return fail("num_ref_frames_in_pic_order_cnt_cycle above 255");
    for (uint32_t i = 0; i < n && r.ok(); i++) s.offset_for_ref_frame.push_back(r.se());
  }
  s.max_num_ref_frames = int(r.ue());
  s.gaps_in_frame_num_allowed = r.flag();
  uint32_t w = r.ue(), h = r.ue();
  if (w > 1023 || h > 1023) return fail("picture larger than 16384 pixels");
  s.width_in_mbs = int(w) + 1;
  s.height_in_map_units = int(h) + 1;
  s.frame_mbs_only = r.flag();
  if (!s.frame_mbs_only) s.mb_adaptive_frame_field = r.flag();
  s.direct_8x8_inference = r.flag();
  if (r.flag()) {
    uint32_t c[4] = {r.ue(), r.ue(), r.ue(), r.ue()};
    for (uint32_t v : c)
      if (v > 8192) return fail("cropping larger than the picture");
    s.crop_left = int(c[0]), s.crop_right = int(c[1]), s.crop_top = int(c[2]), s.crop_bottom = int(c[3]);
  }
  s.vui_present = r.flag();
  if (s.vui_present) parse_vui(r, s.vui);
  if (!r.ok()) return fail(std::string("SPS cut short or corrupt: ") + r.error());
  // (rbsp_trailing_bits follow; not checked: some encoders append extension
  // fields a reader of this version may ignore, §7.4.1.)
  if (s.width() <= 0 || s.height() <= 0) return fail("cropping removes the whole picture");
  return s;
}

// CropUnitX/Y (§7.4.2.1.1): cropping counts in chroma samples, so for 4:2:0
// one unit is 2 pixels both ways; for 4:2:2 2 across, 1 down; 4:4:4 and
// monochrome 1. Interlaced (frame_mbs_only = 0): rows count double.
int Sps::width() const {
  const int unit = chroma_format_idc == 0 || separate_colour_plane ? 1 : (chroma_format_idc == 3 ? 1 : 2);
  return coded_width() - unit * (crop_left + crop_right);
}
int Sps::height() const {
  const int sub_h = chroma_format_idc == 1 && !separate_colour_plane ? 2 : 1;
  const int unit = sub_h * (frame_mbs_only ? 1 : 2);
  return coded_height() - unit * (crop_top + crop_bottom);
}

double Sps::frame_rate() const {
  if (!vui.timing_info || vui.num_units_in_tick == 0) return 0;
  return double(vui.time_scale) / (2.0 * double(vui.num_units_in_tick));
}

std::string Sps::profile_name() const {
  switch (profile_idc) {
    case 66: return constraint(1) ? "Constrained Baseline" : "Baseline";
    case 77: return "Main";
    case 88: return "Extended";
    case 100: return constraint(4) && constraint(5) ? "Constrained High" : constraint(4) ? "Progressive High" : "High";
    case 110: return constraint(3) ? "High 10 Intra" : "High 10";
    case 122: return constraint(3) ? "High 4:2:2 Intra" : "High 4:2:2";
    case 244: return constraint(3) ? "High 4:4:4 Intra" : "High 4:4:4 Predictive";
    case 44: return "CAVLC 4:4:4 Intra";
    default: return "profile " + std::to_string(profile_idc);
  }
}

std::string Sps::level_name() const {
  // Level 1b: level_idc 9, or 11 with constraint_set3 in Baseline/Main/Extended.
  if (level_idc == 9 || (level_idc == 11 && constraint(3) && (profile_idc == 66 || profile_idc == 77 || profile_idc == 88)))
    return "1b";
  return std::to_string(level_idc / 10) + "." + std::to_string(level_idc % 10);
}

std::string Sps::profile_level_id() const {
  char b[8];
  std::snprintf(b, sizeof b, "%02x%02x%02x", profile_idc & 0xff, constraint_flags, level_idc & 0xff);
  return b;
}

}  // namespace wr::h264
