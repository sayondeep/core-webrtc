// h264/pps.h — the picture parameter set: how pictures are coded (Step 27).
//
// Several PPS may exist at once (ids 0-255); each slice names the one it uses,
// and each PPS names its SPS. Syntax: H.264 §7.3.2.2; meaning: §7.4.2.2.
//
// The fields that matter most:
//   entropy_coding_mode_flag   0 = CAVLC (tables of codes: Baseline's only
//                              choice), 1 = CABAC (arithmetic coding, ~10-15 %
//                              smaller, Main and High). Exp-Golomb headers either way.
//   pic_init_qp                the QP every slice starts from; a slice sends
//                              only the difference (slice_qp_delta, an se(v)).
//   num_ref_idx_l0/l1_default  how many reference frames a P (list 0) or
//                              B (lists 0 and 1) slice may choose from.
//   deblocking_filter_control  slices may switch the deblocking filter off or tune it.
//   num_slice_groups > 1       FMO: macroblocks in a chosen pattern instead of
//                              raster order (Baseline only, almost never used).
//   transform_8x8_mode         High: 8x8 blocks besides Step 24's 4x4.

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "core/bytes.h"

namespace wr::h264 {

struct Pps {
  int id = 0;
  int sps_id = 0;
  bool cabac = false;  // entropy_coding_mode_flag
  bool bottom_field_pic_order_in_frame_present = false;
  int num_slice_groups = 1;
  int slice_group_map_type = 0;
  int slice_group_change_rate = 1;  // map types 3-5 (the slice header needs it)
  int num_ref_idx_l0_default = 1, num_ref_idx_l1_default = 1;
  bool weighted_pred = false;
  int weighted_bipred_idc = 0;
  int pic_init_qp = 26, pic_init_qs = 26;
  int chroma_qp_index_offset = 0;
  bool deblocking_filter_control_present = false;
  bool constrained_intra_pred = false;
  bool redundant_pic_cnt_present = false;
  // Only in High-profile streams (present when more_rbsp_data()):
  bool transform_8x8_mode = false;
  bool scaling_matrix_present = false;
  int second_chroma_qp_index_offset = 0;
};

// `rbsp` after the header byte, emulation prevention removed. The PPS's
// scaling lists depend on its SPS's chroma format (4:4:4 has more), hence
// `chroma_format_idc` (1 if the SPS is not known).
std::optional<Pps> parse_pps(const uint8_t* rbsp, size_t size, int chroma_format_idc = 1, std::string* error = nullptr);
inline std::optional<Pps> parse_pps(const Bytes& rbsp, int chroma_format_idc = 1, std::string* error = nullptr) {
  return parse_pps(rbsp.data(), rbsp.size(), chroma_format_idc, error);
}

}  // namespace wr::h264
