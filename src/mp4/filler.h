// filler.h — Step C1.15c2: H.264 pictures written without an encoder, to keep
// a track going when the camera stops (DASH-IF Live Media Ingest §6.2 item 18:
// on input loss the source "SHALL insert filler or replacement content ... as
// valid CMAF segments", marked with the styp brand slat).
//
// Two pictures, both built bit by bit from the stream's own SPS and PPS, so a
// decoder takes them as part of the same stream:
//
//   REPEAT   a P slice whose every macroblock is P_Skip: "copy the reference
//            picture, motion 0, no residual" — the last picture again, exactly.
//            The whole slice data is ONE number, mb_skip_run = the macroblock
//            count. About 7 bytes at 720p:
//
//              first_mb_in_slice ue 0 | slice_type ue 5 (P) | pps_id ue |
//              frame_num u(n) = last + 1 | [pic_order_cnt_lsb = last + 2] |
//              one reference (override 1, ue 0) | no list change | no marking
//              change | slice_qp_delta se 0 | [deblocking off] |
//              mb_skip_run ue 3600 | stop bit
//
//   GREY     an IDR whose every macroblock is I_16x16 with DC prediction and no
//            coefficients. DC prediction without neighbours gives 128 (mid-grey),
//            and every later macroblock predicts 128 from grey neighbours. A
//            segment must start with a keyframe (CMAF), so every segment made
//            only of filler starts with this one. Exactly one byte per macroblock:
//
//              mb_type ue 3 (I_16x16, DC, no coefficients)   00100
//              intra_chroma_pred_mode ue 0 (DC)              1
//              mb_qp_delta se 0                              1
//              DC coeff_token "none" (nC = 0)                1
//
// The numbering continues the real stream: frame_num (and pic_order_cnt_lsb
// with POC type 0) follow the last real frame's slice header, read with Track
// A's parser (src/h264). The grey IDR starts the numbering again.
//
// What it cannot write, and refuses: CABAC (skipping there needs an
// arithmetic coder — Main and High encoders usually use it; the P4's
// Constrained Baseline is CAVLC), interlaced streams, POC type 1, slice
// groups, 4:4:4 and separate colour planes, a stream without reference frames.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "core/bytes.h"
#include "h264/bits.h"
#include "h264/pps.h"
#include "h264/slice.h"
#include "h264/sps.h"

namespace wr::mp4 {

class FillerFrames {
 public:
  // From the track's SPS and PPS (one NAL unit each, header byte included, no
  // start code). nullopt (and why) for a stream this cannot write pictures for.
  static std::optional<FillerFrames> make(const Bytes& sps, const Bytes& pps, std::string* error = nullptr);

  // A real frame went by (an MP4 sample: length-prefixed NAL units). Its first
  // slice header tells where the numbering stands; an SPS or PPS in it (avc3)
  // replaces the track's. False for a sample without a readable slice.
  bool saw(const uint8_t* sample, size_t size, std::string* error = nullptr);

  // The last picture again, numbered after the previous frame (real or filler),
  // as an MP4 sample. False before any picture (saw() or grey()).
  bool repeat(Bytes& sample, std::string* error = nullptr);

  // A mid-grey IDR, as an MP4 sample: a decoder can start here.
  void grey(Bytes& sample);

  int macroblocks() const { return sps_.width_in_mbs * sps_.height_in_map_units; }

 private:
  FillerFrames() = default;
  void finish(int ref_idc, int type, h264::BitWriter& w, Bytes& sample) const;
  void write_poc(h264::BitWriter& w, int poc_lsb) const;
  int chroma_array_type() const { return sps_.separate_colour_plane ? 0 : sps_.chroma_format_idc; }

  h264::Sps sps_;
  h264::Pps pps_;
  h264::ParameterSets params_;  // for reading the real frames' slice headers
  bool have_picture_ = false;
  int frame_num_ = 0;        // of the last picture
  bool last_was_reference_ = true;
  int poc_lsb_ = 0;          // POC type 0
  int idr_pic_id_ = 0;       // of the last IDR: the next one must differ
};

}  // namespace wr::mp4
