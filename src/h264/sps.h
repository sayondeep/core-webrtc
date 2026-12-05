// h264/sps.h — the sequence parameter set: what the whole video is (Step 27).
//
// A decoder needs the SPS before it can read anything else: the picture size,
// how frames are numbered, which tools the profile allows. Encoders send it
// before every keyframe, so a viewer who joins late can start there.
// Syntax: H.264 §7.3.2.1.1 (fields read in exactly that order; Step 26 read
// the first ones by hand). Meaning: §7.4.2.1.1.
//
// PROFILE = which tools the stream may use (a decoder must support them all):
//    66 Baseline  CAVLC only, no B-frames, no interlace: cheap to decode.
//                 With constraint_set1 = 1 it is "Constrained Baseline" (42e0..),
//                 the one every WebRTC endpoint must support.
//    77 Main      + B-frames, CABAC, interlace.
//   100 High      + 8x8 transform, scaling matrices: what cameras and x264 use.
//   110 / 122 / 244: High 10, High 4:2:2, High 4:4:4 (more bits, more colour).
// LEVEL = how much work per second: level_idc 30 = "3.0". Each level caps
// macroblocks per second and per frame, and the bitrate (Table A-1):
//   3.0  40 500 MB/s   720x576 at 25      3.1  108 000  1280x720 at 30
//   4.0  245 760       1920x1080 at 30    5.1  983 040  4096x2160 at 30
// SDP's profile-level-id is SPS bytes 1-3: profile_idc, the constraint flags
// byte, level_idc. 42e01f = Constrained Baseline 3.1.
//
// SIZE: the picture is coded in whole 16x16 macroblocks; frame_crop_* says how
// much to hide. 1080 rows = 68 macroblock rows = 1088, cropped by 8.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::h264 {

// Video usability information (Annex E): optional hints for display and timing.
struct Vui {
  bool aspect_ratio_info = false;
  int aspect_ratio_idc = 0;         // 1 = square pixels, 255 = sar_width:sar_height
  int sar_width = 1, sar_height = 1;
  bool video_signal_type = false;
  int video_format = 5;             // 5 = unspecified
  bool full_range = false;          // false: Y 16-235 (Step 23's "limited range")
  int colour_primaries = 2, transfer_characteristics = 2, matrix_coefficients = 2;  // 2 = unspecified
  bool timing_info = false;
  uint32_t num_units_in_tick = 0, time_scale = 0;
  bool fixed_frame_rate = false;
  bool nal_hrd = false, vcl_hrd = false;  // buffer models (read past, not kept)
  bool bitstream_restriction = false;
  int max_num_reorder_frames = -1;  // frames a decoder must hold back (0 = no B-frame reordering)
  int max_dec_frame_buffering = -1;
};

struct Sps {
  int profile_idc = 0;
  uint8_t constraint_flags = 0;  // the whole byte: set0 = 0x80 ... set5 = 0x04
  int level_idc = 0;
  int id = 0;
  // High profiles only (otherwise these defaults, §7.4.2.1.1):
  int chroma_format_idc = 1;  // 0 monochrome, 1 4:2:0, 2 4:2:2, 3 4:4:4
  bool separate_colour_plane = false;
  int bit_depth_luma = 8, bit_depth_chroma = 8;
  bool transform_bypass = false;
  bool scaling_matrix_present = false;

  int log2_max_frame_num = 4;  // frame_num in slice headers has this many bits
  int poc_type = 0;            // how display order is computed (0, 1 or 2)
  int log2_max_poc_lsb = 4;    // poc_type 0: bits of pic_order_cnt_lsb
  bool delta_pic_order_always_zero = false;  // poc_type 1 ...
  int offset_for_non_ref_pic = 0, offset_for_top_to_bottom_field = 0;
  std::vector<int> offset_for_ref_frame;

  int max_num_ref_frames = 0;
  bool gaps_in_frame_num_allowed = false;
  int width_in_mbs = 0;          // pic_width_in_mbs_minus1 + 1
  int height_in_map_units = 0;   // pic_height_in_map_units_minus1 + 1
  bool frame_mbs_only = true;    // false: the stream may be interlaced
  bool mb_adaptive_frame_field = false;
  bool direct_8x8_inference = false;
  int crop_left = 0, crop_right = 0, crop_top = 0, crop_bottom = 0;  // in crop units
  bool vui_present = false;
  Vui vui;

  bool constraint(int n) const { return constraint_flags >> (7 - n) & 1; }
  // Whole macroblocks.
  int coded_width() const { return width_in_mbs * 16; }
  int coded_height() const { return height_in_map_units * 16 * (frame_mbs_only ? 1 : 2); }
  // After cropping: the picture to show (§7.4.2.1.1, CropUnitX / CropUnitY).
  int width() const;
  int height() const;
  // From the VUI timing (0 if absent). H.264 counts time in fields: a frame
  // lasts 2 ticks, so frames/s = time_scale / (2 * num_units_in_tick).
  double frame_rate() const;
  // "Constrained Baseline", "High 4:2:2", ...; level as "3.1" (or "1b").
  std::string profile_name() const;
  std::string level_name() const;
  // The 6 hex digits of SDP's profile-level-id, e.g. "42c01e".
  std::string profile_level_id() const;
};

// `rbsp`: the unit's payload after the header byte, emulation prevention removed.
std::optional<Sps> parse_sps(const uint8_t* rbsp, size_t size, std::string* error = nullptr);
inline std::optional<Sps> parse_sps(const Bytes& rbsp, std::string* error = nullptr) {
  return parse_sps(rbsp.data(), rbsp.size(), error);
}

}  // namespace wr::h264
