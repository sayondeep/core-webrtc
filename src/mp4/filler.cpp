// filler.cpp — Step C1.15c2: the P_Skip and grey pictures. See filler.h.
//
// Field by field in the order of H.264 §7.3.3 (slice header), §7.3.4 (slice
// data) and §7.3.5 (macroblock layer).

#include "mp4/filler.h"

#include <algorithm>

#include "h264/bits.h"
#include "h264/nal.h"

namespace wr::mp4 {

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

h264::NalUnit unit(const uint8_t* data, size_t size) {
  h264::NalUnit n;
  n.data = data;
  n.size = size;
  return n;
}

}  // namespace

std::optional<FillerFrames> FillerFrames::make(const Bytes& sps, const Bytes& pps, std::string* error) {
  FillerFrames f;
  std::string why;
  if (sps.empty() || pps.empty() || !f.params_.add(unit(sps.data(), sps.size()), &why) ||
      !f.params_.add(unit(pps.data(), pps.size()), &why))
    return fail(error, "filler: unreadable SPS or PPS" + (why.empty() ? "" : ": " + why)), std::nullopt;
  f.pps_ = f.params_.pps.begin()->second;
  auto s = f.params_.sps.find(f.pps_.sps_id);
  if (s == f.params_.sps.end()) return fail(error, "filler: the PPS refers to another SPS"), std::nullopt;
  f.sps_ = s->second;
  const h264::Sps& q = f.sps_;
  const h264::Pps& p = f.pps_;
  const char* refused = p.cabac                   ? "CABAC (skipping needs an arithmetic coder; the stream's encoder uses it)"
                        : !q.frame_mbs_only       ? "an interlaced stream"
                        : q.poc_type == 1         ? "picture order count type 1"
                        : p.num_slice_groups != 1 ? "slice groups"
                        : q.separate_colour_plane || q.chroma_format_idc == 3 ? "4:4:4 video"
                        : q.max_num_ref_frames < 1 ? "a stream without reference frames"
                                                   : nullptr;
  if (refused) return fail(error, std::string("filler cannot be written for ") + refused), std::nullopt;
  return f;
}

bool FillerFrames::saw(const uint8_t* sample, size_t size, std::string* error) {
  for (size_t pos = 0; pos + 4 <= size;) {
    const size_t len = size_t(sample[pos]) << 24 | size_t(sample[pos + 1]) << 16 | size_t(sample[pos + 2]) << 8 | sample[pos + 3];
    pos += 4;
    if (len == 0 || len > size - pos) break;
    const h264::NalUnit n = unit(sample + pos, len);
    pos += len;
    if (n.type() == h264::kNalSps || n.type() == h264::kNalPps) {
      // avc3: parameter sets in the stream replace the track's (a changed SPS changes the pictures).
      std::string why;
      if (params_.add(n, &why)) {
        pps_ = params_.pps.begin()->second;
        auto s = params_.sps.find(pps_.sps_id);
        if (s != params_.sps.end()) sps_ = s->second;
      }
      continue;
    }
    if (!n.is_slice()) continue;
    // Only the header is needed: parse the first bytes (a slice is up to ~100 KB, its
    // header a few bytes); a header longer than that (long reference lists) gets the whole unit.
    std::optional<h264::SliceHeader> h = h264::parse_slice_header(unit(n.data, std::min<size_t>(n.size, 64)), params_);
    if (!h) h = h264::parse_slice_header(n, params_);
    if (!h) return fail(error, "filler: the frame's slice header cannot be read");
    frame_num_ = h->frame_num;
    last_was_reference_ = h->nal_ref_idc != 0;
    poc_lsb_ = h->poc_lsb;
    if (h->idr()) idr_pic_id_ = h->idr_pic_id;
    have_picture_ = true;
    return true;
  }
  return fail(error, "filler: no slice in the frame");
}

void FillerFrames::write_poc(h264::BitWriter& w, int poc_lsb) const {
  if (sps_.poc_type != 0) return;  // type 2: the order follows frame_num, nothing in the header
  w.u(sps_.log2_max_poc_lsb, uint32_t(poc_lsb));
  if (pps_.bottom_field_pic_order_in_frame_present) w.se(0);  // delta_pic_order_cnt_bottom
}

// The slice's last fields, the stop bit, the NAL header and the length prefix.
void FillerFrames::finish(int ref_idc, int type, h264::BitWriter& w, Bytes& sample) const {
  w.rbsp_trailing_bits();
  const Bytes escaped = h264::escape_rbsp(w.bytes().data(), w.bytes().size());
  const uint32_t len = uint32_t(escaped.size() + 1);
  sample = {uint8_t(len >> 24), uint8_t(len >> 16), uint8_t(len >> 8), uint8_t(len), uint8_t(ref_idc << 5 | type)};
  sample.insert(sample.end(), escaped.begin(), escaped.end());
}

bool FillerFrames::repeat(Bytes& sample, std::string* error) {
  if (!have_picture_) return fail(error, "filler: no picture to repeat yet");
  // A reference picture counts frame_num up; after a non-reference one it stays (§7.4.3).
  const int frame_num = (last_was_reference_ ? frame_num_ + 1 : frame_num_) % (1 << sps_.log2_max_frame_num);
  const int poc_lsb = (poc_lsb_ + 2) % (1 << sps_.log2_max_poc_lsb);
  h264::BitWriter w;
  w.ue(0);                                          // first_mb_in_slice
  w.ue(5);                                          // slice_type: P, and every slice of the picture is
  w.ue(uint32_t(pps_.id));                          // pic_parameter_set_id
  w.u(sps_.log2_max_frame_num, uint32_t(frame_num));
  write_poc(w, poc_lsb);
  if (pps_.redundant_pic_cnt_present) w.ue(0);      // redundant_pic_cnt
  w.flag(true);                                     // num_ref_idx_active_override_flag:
  w.ue(0);                                          //   one reference picture
  w.flag(false);                                    // ref_pic_list_modification_flag_l0
  if (pps_.weighted_pred) {                         // pred_weight_table: all weights the default
    w.ue(0);                                        //   luma_log2_weight_denom
    if (chroma_array_type() != 0) w.ue(0);          //   chroma_log2_weight_denom
    w.flag(false);                                  //   luma_weight_l0_flag
    if (chroma_array_type() != 0) w.flag(false);    //   chroma_weight_l0_flag
  }
  w.flag(false);                                    // dec_ref_pic_marking: adaptive_ref_pic_marking_mode_flag
  w.se(0);                                          // slice_qp_delta
  if (pps_.deblocking_filter_control_present) w.ue(1);  // disable_deblocking_filter_idc: off
  // slice_data: every macroblock skipped. After the run, no more data: the slice ends.
  w.ue(uint32_t(macroblocks()));                    // mb_skip_run
  finish(1, h264::kNalSlice, w, sample);
  frame_num_ = frame_num;
  last_was_reference_ = true;
  poc_lsb_ = poc_lsb;
  return true;
}

void FillerFrames::grey(Bytes& sample) {
  const int idr_pic_id = (idr_pic_id_ + 1) % 65536;  // two IDRs in a row must differ (§7.4.3)
  h264::BitWriter w;
  w.ue(0);                                          // first_mb_in_slice
  w.ue(7);                                          // slice_type: I, and every slice of the picture is
  w.ue(uint32_t(pps_.id));                          // pic_parameter_set_id
  w.u(sps_.log2_max_frame_num, 0);                  // frame_num: an IDR starts at 0
  w.ue(uint32_t(idr_pic_id));                       // idr_pic_id
  write_poc(w, 0);
  if (pps_.redundant_pic_cnt_present) w.ue(0);      // redundant_pic_cnt
  w.flag(false);                                    // dec_ref_pic_marking: no_output_of_prior_pics_flag
  w.flag(false);                                    //   long_term_reference_flag
  w.se(0);                                          // slice_qp_delta
  if (pps_.deblocking_filter_control_present) w.ue(1);  // disable_deblocking_filter_idc: off
  // slice_data: one byte per macroblock.
  const bool chroma = chroma_array_type() == 1 || chroma_array_type() == 2;
  for (int i = 0; i < macroblocks(); i++) {
    w.ue(3);                                        // mb_type I_16x16_2_0_0: DC prediction, no coefficients
    if (chroma) w.ue(0);                            // intra_chroma_pred_mode: DC
    w.se(0);                                        // mb_qp_delta
    w.u(1, 1);                                      // Intra16x16DCLevel: coeff_token "no coefficients" (nC 0)
  }
  finish(3, h264::kNalIdr, w, sample);
  frame_num_ = 0;
  last_was_reference_ = true;
  poc_lsb_ = 0;
  idr_pic_id_ = idr_pic_id;
  have_picture_ = true;
}

}  // namespace wr::mp4
