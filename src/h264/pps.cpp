#include "h264/pps.h"

#include "h264/bits.h"

namespace wr::h264 {

namespace {

void skip_scaling_list(BitReader& r, int size) {  // as in sps.cpp (§7.3.2.1.1.1)
  int last = 8, next = 8;
  for (int j = 0; j < size && r.ok(); j++) {
    if (next != 0) next = (last + r.se() + 256) % 256;
    last = next == 0 ? last : next;
  }
}

int ceil_log2(int v) {
  int n = 0;
  while ((1 << n) < v) n++;
  return n;
}

}  // namespace

std::optional<Pps> parse_pps(const uint8_t* rbsp, size_t size, int chroma_format_idc, std::string* error) {
  auto fail = [&](const std::string& why) -> std::optional<Pps> {
    if (error) *error = why;
    return std::nullopt;
  };
  BitReader r(rbsp, size);
  Pps p;
  uint32_t id = r.ue(), sps_id = r.ue();
  if (id > 255) return fail("pic_parameter_set_id above 255");
  if (sps_id > 31) return fail("seq_parameter_set_id above 31");
  p.id = int(id), p.sps_id = int(sps_id);
  p.cabac = r.flag();
  p.bottom_field_pic_order_in_frame_present = r.flag();
  uint32_t groups = r.ue() + 1;
  if (groups > 8) return fail("more than 8 slice groups");
  p.num_slice_groups = int(groups);
  if (groups > 1) {
    // FMO (§7.3.2.2): read past the slice group map.
    p.slice_group_map_type = int(r.ue());
    switch (p.slice_group_map_type) {
      case 0:
        for (uint32_t i = 0; i < groups && r.ok(); i++) r.ue();  // run_length_minus1
        break;
      case 2:
        for (uint32_t i = 0; i + 1 < groups && r.ok(); i++) r.ue(), r.ue();  // top_left, bottom_right
        break;
      case 3:
      case 4:
      case 5:
        r.flag();  // change direction
        p.slice_group_change_rate = int(r.ue()) + 1;
        break;
      case 6: {
        uint32_t n = r.ue() + 1;  // pic_size_in_map_units
        if (n > 139264) return fail("slice group map larger than any level allows");
        int bits = ceil_log2(int(groups));
        for (uint32_t i = 0; i < n && r.ok(); i++) r.u(bits);
        break;
      }
      default:
        if (p.slice_group_map_type > 6) return fail("slice_group_map_type above 6");
    }
  }
  uint32_t l0 = r.ue() + 1, l1 = r.ue() + 1;
  if (l0 > 32 || l1 > 32) return fail("more than 32 reference indices");
  p.num_ref_idx_l0_default = int(l0), p.num_ref_idx_l1_default = int(l1);
  p.weighted_pred = r.flag();
  p.weighted_bipred_idc = int(r.u(2));
  p.pic_init_qp = 26 + r.se();
  p.pic_init_qs = 26 + r.se();
  p.chroma_qp_index_offset = r.se();
  p.deblocking_filter_control_present = r.flag();
  p.constrained_intra_pred = r.flag();
  p.redundant_pic_cnt_present = r.flag();
  if (r.ok() && r.more_rbsp_data()) {
    p.transform_8x8_mode = r.flag();
    p.scaling_matrix_present = r.flag();
    if (p.scaling_matrix_present) {
      int lists = 6 + (chroma_format_idc != 3 ? 2 : 6) * (p.transform_8x8_mode ? 1 : 0);
      for (int i = 0; i < lists && r.ok(); i++)
        if (r.flag()) skip_scaling_list(r, i < 6 ? 16 : 64);
    }
    p.second_chroma_qp_index_offset = r.se();
  } else {
    p.second_chroma_qp_index_offset = p.chroma_qp_index_offset;
  }
  if (!r.ok()) return fail(std::string("PPS cut short or corrupt: ") + r.error());
  // QP may go below 0 for more than 8 bits per sample (down to -6 x (bit depth - 8)).
  if (p.pic_init_qp < -36 || p.pic_init_qp > 51) return fail("pic_init_qp outside -36..51");
  if (p.chroma_qp_index_offset < -12 || p.chroma_qp_index_offset > 12) return fail("chroma_qp_index_offset outside -12..12");
  return p;
}

}  // namespace wr::h264
