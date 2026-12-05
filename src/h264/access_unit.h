// h264/access_unit.h — from NAL units to frames (Step 27).
//
// An ACCESS UNIT is everything that belongs to one picture: e.g. for a
// keyframe from x264
//
//     SPS  PPS  SEI  IDR-slice              (four NAL units, one frame)
//
// and for the next frames just one slice each. A camera's encoder hands over
// one access unit per frame; a file or a network stream must be cut into them.
// Where does one end? (§7.4.1.2.3, §7.4.1.2.4)
//   - an AUD, SPS, PPS or SEI after a slice starts the next access unit;
//   - a slice starts a new PICTURE when its header differs from the previous
//     slice's in a way slices of one picture never do: frame_num, PPS, IDR or
//     not, IDR id, POC fields, "referenced or not". (first_mb_in_slice == 0 is
//     the usual sign, but not the rule.)
//
// A KEYFRAME, for WebRTC and for recording, is an access unit with an IDR
// slice: decoding can start there, and nothing after it refers back.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "h264/nal.h"
#include "h264/slice.h"

namespace wr::h264 {

struct AccessUnit {
  size_t offset = 0, size = 0;  // bytes in the buffer, start codes included
  std::vector<NalUnit> nals;
  int slices = 0;
  bool idr = false;
  // The picture's type: B if any slice is B, else P if any is P, else I.
  SliceType type = SliceType::I;
  bool has_picture() const { return slices > 0; }
  SliceHeader first_slice;  // valid when has_picture()
  int poc = 0;              // display position (from the first slice)
  int display_index = -1;   // position in display order, counted from the last IDR
  int qp = 0;               // the first slice's QP
};

struct Stream {
  ParameterSets params;
  std::vector<AccessUnit> units;  // decoding order
  std::vector<std::string> errors;  // problems found (the units around them are still listed)
};

// Cuts a whole Annex-B buffer into access units, parsing every SPS, PPS and
// slice header on the way. The NalUnits point into `data`: keep it alive.
Stream analyze(const uint8_t* data, size_t size);

}  // namespace wr::h264
