#include "h264/slice.h"

#include <algorithm>

#include "h264/bits.h"

namespace wr::h264 {

const char* slice_type_name(SliceType t) {
  switch (t) {
    case SliceType::P: return "P";
    case SliceType::B: return "B";
    case SliceType::I: return "I";
    case SliceType::SP: return "SP";
    case SliceType::SI: return "SI";
  }
  return "?";
}

bool ParameterSets::add(const NalUnit& nal, std::string* error) {
  Bytes rbsp = nal_rbsp(nal);
  if (nal.type() == kNalSps) {
    auto s = parse_sps(rbsp, error);
    if (!s) return false;
    sps[s->id] = *s;
    return true;
  }
  if (nal.type() == kNalPps) {
    // The PPS's scaling lists depend on its SPS's chroma format: peek at its
    // sps id (the second ue(v)) to find it.
    BitReader peek(rbsp);
    peek.ue();
    auto it = sps.find(int(peek.ue()));
    auto p = parse_pps(rbsp, it != sps.end() ? it->second.chroma_format_idc : 1, error);
    if (!p) return false;
    pps[p->id] = *p;
    return true;
  }
  if (error) *error = "not an SPS or PPS";
  return false;
}

namespace {

int ceil_log2(uint32_t v) {
  int n = 0;
  while ((uint64_t(1) << n) < v) n++;
  return n;
}

// ref_pic_list_modification() for one list (§7.3.3.1): read past.
void skip_list_modification(BitReader& r) {
  if (!r.flag()) return;
  for (int n = 0; n < 100 && r.ok(); n++) {
    uint32_t idc = r.ue();
    if (idc == 3) return;
    if (idc > 5) break;  // corrupt
    r.ue();              // abs_diff_pic_num_minus1, long_term_pic_num, or abs_diff_view_idx
  }
  r.skip(r.bits_left() + 1);  // never ended: corrupt; force the error
}

// pred_weight_table() (§7.3.3.2): read past.
void skip_pred_weights(BitReader& r, int chroma_array_type, int l0, int l1, bool b_slice) {
  r.ue();  // luma_log2_weight_denom
  if (chroma_array_type != 0) r.ue();
  for (int list = 0; list < (b_slice ? 2 : 1); list++)
    for (int i = 0; i < (list ? l1 : l0) && r.ok(); i++) {
      if (r.flag()) r.se(), r.se();
      if (chroma_array_type != 0 && r.flag())
        for (int j = 0; j < 2; j++) r.se(), r.se();
    }
}

// dec_ref_pic_marking() (§7.3.3.3): read past, noting what matters.
void read_ref_marking(BitReader& r, SliceHeader& h) {
  if (h.idr()) {
    r.flag();  // no_output_of_prior_pics
    h.long_term_reference = r.flag();
    return;
  }
  if (!r.flag()) return;  // adaptive_ref_pic_marking_mode_flag: 0 = sliding window
  for (int n = 0; n < 100 && r.ok(); n++) {
    uint32_t mmco = r.ue();
    if (mmco == 0) return;
    if (mmco > 6) break;
    if (mmco == 5) h.mmco5 = true;
    if (mmco == 1 || mmco == 3) r.ue();  // difference_of_pic_nums_minus1
    if (mmco == 2) r.ue();               // long_term_pic_num
    if (mmco == 3 || mmco == 6) r.ue();  // long_term_frame_idx
    if (mmco == 4) r.ue();               // max_long_term_frame_idx_plus1
  }
  r.skip(r.bits_left() + 1);
}

}  // namespace

std::optional<SliceHeader> parse_slice_header(const NalUnit& nal, const ParameterSets& params, std::string* error) {
  auto fail = [&](const std::string& why) -> std::optional<SliceHeader> {
    if (error) *error = why;
    return std::nullopt;
  };
  if (!nal.is_slice()) return fail("not a slice");
  Bytes rbsp = nal_rbsp(nal);
  BitReader r(rbsp);
  SliceHeader h;
  h.nal_type = nal.type(), h.nal_ref_idc = nal.ref_idc();
  h.first_mb = int(r.ue());
  h.slice_type_raw = int(r.ue());
  if (h.slice_type_raw > 9) return fail("slice_type above 9");
  h.type = SliceType(h.slice_type_raw % 5);
  h.pps_id = int(r.ue());
  auto pi = params.pps.find(h.pps_id);
  if (pi == params.pps.end()) return fail("slice refers to PPS " + std::to_string(h.pps_id) + ", not seen");
  const Pps& pps = pi->second;
  auto si = params.sps.find(pps.sps_id);
  if (si == params.sps.end()) return fail("PPS refers to SPS " + std::to_string(pps.sps_id) + ", not seen");
  const Sps& sps = si->second;
  if (h.idr() && h.type != SliceType::I && h.type != SliceType::SI) return fail("an IDR slice that is not I");

  if (sps.separate_colour_plane) h.colour_plane_id = int(r.u(2));
  h.frame_num = int(r.u(sps.log2_max_frame_num));
  if (!sps.frame_mbs_only) {
    h.field_pic = r.flag();
    if (h.field_pic) h.bottom_field = r.flag();
  }
  if (h.idr()) h.idr_pic_id = int(r.ue());
  if (sps.poc_type == 0) {
    h.poc_lsb = int(r.u(sps.log2_max_poc_lsb));
    if (pps.bottom_field_pic_order_in_frame_present && !h.field_pic) h.delta_poc_bottom = r.se();
  }
  if (sps.poc_type == 1 && !sps.delta_pic_order_always_zero) {
    h.delta_poc[0] = r.se();
    if (pps.bottom_field_pic_order_in_frame_present && !h.field_pic) h.delta_poc[1] = r.se();
  }
  if (pps.redundant_pic_cnt_present) h.redundant_pic_cnt = int(r.ue());
  const bool b = h.type == SliceType::B, p = h.type == SliceType::P || h.type == SliceType::SP;
  if (b) h.direct_spatial_mv_pred = r.flag();
  h.num_ref_idx_l0 = pps.num_ref_idx_l0_default;
  h.num_ref_idx_l1 = pps.num_ref_idx_l1_default;
  if (p || b) {
    if (r.flag()) {  // num_ref_idx_active_override_flag
      h.num_ref_idx_l0 = int(r.ue()) + 1;
      if (b) h.num_ref_idx_l1 = int(r.ue()) + 1;
    }
    if (h.num_ref_idx_l0 > 32 || h.num_ref_idx_l1 > 32) return fail("more than 32 active references");
  }
  if (h.type != SliceType::I && h.type != SliceType::SI) {
    skip_list_modification(r);
    if (b) skip_list_modification(r);
  }
  const int chroma_array_type = sps.separate_colour_plane ? 0 : sps.chroma_format_idc;
  if ((pps.weighted_pred && p) || (pps.weighted_bipred_idc == 1 && b))
    skip_pred_weights(r, chroma_array_type, h.num_ref_idx_l0, h.num_ref_idx_l1, b);
  if (h.nal_ref_idc != 0) read_ref_marking(r, h);
  if (pps.cabac && h.type != SliceType::I && h.type != SliceType::SI) {
    h.cabac_init_idc = int(r.ue());
    if (h.cabac_init_idc > 2) return fail("cabac_init_idc above 2");
  }
  h.slice_qp_delta = r.se();
  h.qp = pps.pic_init_qp + h.slice_qp_delta;
  if (h.type == SliceType::SP || h.type == SliceType::SI) {
    if (h.type == SliceType::SP) r.flag();  // sp_for_switch_flag
    r.se();                                 // slice_qs_delta
  }
  if (pps.deblocking_filter_control_present) {
    h.disable_deblocking_filter_idc = int(r.ue());
    if (h.disable_deblocking_filter_idc > 2) return fail("disable_deblocking_filter_idc above 2");
    if (h.disable_deblocking_filter_idc != 1) {
      h.slice_alpha_c0_offset = 2 * r.se();
      h.slice_beta_offset = 2 * r.se();
    }
  }
  if (pps.num_slice_groups > 1 && pps.slice_group_map_type >= 3 && pps.slice_group_map_type <= 5) {
    uint32_t map_units = uint32_t(sps.width_in_mbs) * uint32_t(sps.height_in_map_units);
    r.u(ceil_log2(map_units / uint32_t(pps.slice_group_change_rate) + 1));  // slice_group_change_cycle
  }
  if (!r.ok()) return fail(std::string("slice header cut short or corrupt: ") + r.error());
  if (h.qp < -6 * (sps.bit_depth_luma - 8) || h.qp > 51) return fail("slice QP outside the allowed range");
  if (h.first_mb >= sps.width_in_mbs * sps.height_in_map_units * (h.field_pic || sps.frame_mbs_only ? 1 : 2))
    return fail("first_mb_in_slice beyond the picture");
  h.header_bits = r.position();
  return h;
}

int PocCounter::next(const SliceHeader& h, const Sps& sps) {
  if (sps.poc_type == 0) {
    // §8.2.1.1: only the low bits are sent; the high part (MSB) is deduced
    // from the jump: a big drop of the low bits means they wrapped around.
    if (h.idr()) prev_msb_ = 0, prev_lsb_ = 0;
    const int max_lsb = 1 << sps.log2_max_poc_lsb;
    int msb = prev_msb_;
    if (h.poc_lsb < prev_lsb_ && prev_lsb_ - h.poc_lsb >= max_lsb / 2) msb += max_lsb;
    else if (h.poc_lsb > prev_lsb_ && h.poc_lsb - prev_lsb_ > max_lsb / 2) msb -= max_lsb;
    const int top = msb + h.poc_lsb, bottom = top + h.delta_poc_bottom;
    if (h.nal_ref_idc != 0) prev_msb_ = msb, prev_lsb_ = h.poc_lsb;
    return h.field_pic ? (h.bottom_field ? bottom : top) : std::min(top, bottom);
  }
  // Types 1 and 2: from frame_num. FrameNumOffset grows each time frame_num wraps.
  const int max_frame_num = 1 << sps.log2_max_frame_num;
  int offset = h.idr() ? 0 : prev_frame_num_ > h.frame_num ? prev_offset_ + max_frame_num : prev_offset_;
  prev_frame_num_ = h.frame_num, prev_offset_ = offset;
  if (sps.poc_type == 2) {
    // §8.2.1.3: display order = decoding order. 2 per frame; a picture nobody
    // refers to slots in just before (odd).
    if (h.idr()) return 0;
    return 2 * (offset + h.frame_num) - (h.nal_ref_idc == 0 ? 1 : 0);
  }
  // §8.2.1.2: an expected POC from a repeating cycle of offsets, plus a delta.
  const int n = int(sps.offset_for_ref_frame.size());
  int abs_frame_num = n != 0 ? offset + h.frame_num : 0;
  if (h.nal_ref_idc == 0 && abs_frame_num > 0) abs_frame_num--;
  int expected = 0;
  if (abs_frame_num > 0) {
    int per_cycle = 0;
    for (int o : sps.offset_for_ref_frame) per_cycle += o;
    int cycles = (abs_frame_num - 1) / n, in_cycle = (abs_frame_num - 1) % n;
    expected = cycles * per_cycle;
    for (int i = 0; i <= in_cycle; i++) expected += sps.offset_for_ref_frame[size_t(i)];
  }
  if (h.nal_ref_idc == 0) expected += sps.offset_for_non_ref_pic;
  const int top = expected + h.delta_poc[0];
  const int bottom = top + sps.offset_for_top_to_bottom_field + h.delta_poc[1];
  return h.field_pic ? (h.bottom_field ? bottom : top) : std::min(top, bottom);
}

}  // namespace wr::h264
