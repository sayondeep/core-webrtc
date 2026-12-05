// h264/slice.h — slice headers: what kind of picture this is (Step 27).
//
// A picture is coded as one or more SLICES (each a NAL unit of type 1 or 5).
// Every slice starts with a header (§7.3.3) that a decoder needs before the
// macroblocks: which PPS (and so which SPS), the slice type, the frame number,
// the display position, the QP. It can only be read with the SPS and PPS at
// hand: field widths come from them (frame_num has log2_max_frame_num bits).
//
// SLICE TYPES (slice_type % 5): 0 P, 1 B, 2 I, 3 SP, 4 SI (SP/SI: Extended
// profile only). Values 5-9 mean the same, plus "every slice of this picture
// has this type".
//
// DECODING ORDER IS NOT DISPLAY ORDER. A B-frame is predicted from a frame
// before it AND one after it, so the later frame must be sent first:
//
//     display:   I0  B1  B2  P3  B4  B5  P6
//     sent:      I0  P3  B1  B2  P6  B4  B5
//
// Each picture carries its display position, the PICTURE ORDER COUNT (POC),
// computed from slice header fields in one of three ways (the SPS's
// pic_order_cnt_type, §8.2.1). Type 2 means POC follows decoding order: no
// reordering possible, i.e. no B-frames: what WebRTC streams use, because
// reordering costs a frame of latency per B-frame.
//
// SIMPLIFIED: memory_management_control_operation 5 ("forget all references"
// inside a stream, rare) is not applied to the POC.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "core/bytes.h"
#include "h264/nal.h"
#include "h264/pps.h"
#include "h264/sps.h"

namespace wr::h264 {

enum class SliceType { P = 0, B = 1, I = 2, SP = 3, SI = 4 };
const char* slice_type_name(SliceType t);

// The SPS and PPS seen so far, by id. A new one with the same id replaces the old.
struct ParameterSets {
  std::map<int, Sps> sps;
  std::map<int, Pps> pps;
  // Parses an SPS or PPS unit and stores it; false (and `error`) if it is broken.
  bool add(const NalUnit& nal, std::string* error = nullptr);
};

struct SliceHeader {
  int nal_type = 0, nal_ref_idc = 0;
  int first_mb = 0;
  int slice_type_raw = 0;
  SliceType type = SliceType::I;
  int pps_id = 0;
  int colour_plane_id = 0;
  int frame_num = 0;
  bool field_pic = false, bottom_field = false;
  int idr_pic_id = 0;
  int poc_lsb = 0, delta_poc_bottom = 0;
  int delta_poc[2] = {0, 0};
  int redundant_pic_cnt = 0;
  bool direct_spatial_mv_pred = false;
  int num_ref_idx_l0 = 0, num_ref_idx_l1 = 0;  // active in this slice
  bool long_term_reference = false;            // IDR: kept as a long-term reference
  bool mmco5 = false;                          // a "forget all references" operation was present
  int cabac_init_idc = 0;
  int slice_qp_delta = 0;
  int qp = 0;  // pic_init_qp + slice_qp_delta: where this slice's QP starts
  int disable_deblocking_filter_idc = 0;
  int slice_alpha_c0_offset = 0, slice_beta_offset = 0;
  size_t header_bits = 0;  // where the macroblock data begins (bits into the RBSP)

  bool idr() const { return nal_type == kNalIdr; }
};

// `nal` must be a slice (type 1 or 5); `params` must hold its PPS and SPS.
std::optional<SliceHeader> parse_slice_header(const NalUnit& nal, const ParameterSets& params,
                                              std::string* error = nullptr);

// Picture order count (§8.2.1), fed one picture at a time in decoding order.
class PocCounter {
 public:
  int next(const SliceHeader& first_slice, const Sps& sps);

 private:
  int prev_msb_ = 0, prev_lsb_ = 0;           // type 0
  int prev_frame_num_ = 0, prev_offset_ = 0;  // types 1 and 2
};

}  // namespace wr::h264
