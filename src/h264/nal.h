// h264/nal.h — NAL units: how an H.264 stream is cut into pieces (Step 27).
//
// An encoder's output is a sequence of NAL units ("network abstraction layer"):
// self-contained pieces, each starting with a one-byte header (§7.3.1):
//
//     bit 7      forbidden_zero_bit   always 0 (1 = "this unit is damaged")
//     bits 6-5   nal_ref_idc          0 = no other picture refers to this one:
//                                     it may be dropped without harm
//     bits 4-0   nal_unit_type        what the unit is (Table 7-1):
//
//       1  slice of a non-IDR picture   (a P or B frame, or a non-IDR I frame)
//       5  slice of an IDR picture      (a keyframe: decoding can start here)
//       6  SEI      extra information (x264 writes its settings here)
//       7  SPS      sequence parameter set: profile, level, size, frame rate
//       8  PPS      picture parameter set: entropy coder, starting QP, ...
//       9  AUD      access unit delimiter: "a new frame starts"
//
// ANNEX B (a .h264 file, the P4 encoder's output) puts a START CODE in front of
// every unit: 00 00 01, or 00 00 00 01 (the 4-byte form is used before SPS,
// PPS and the first unit of a frame). A reader scans for them. MP4 and RTP use
// other framings (a length in front, one unit per packet); the units are the same.
//
// EMULATION PREVENTION. The payload must never contain 00 00 01 (it would look
// like a start code), nor 00 00 00 or 00 00 02. So the encoder inserts a 0x03
// after every 00 00 that is followed by 00, 01, 02 or 03:
//
//     RBSP (what the syntax tables describe)    00 00 01 ..  ->  00 00 03 01 ..
//
// The decoder removes every 03 that follows 00 00 before reading any field.
// Forget it, and every field after the first 03 is off by 8 bits.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "core/bytes.h"

namespace wr::h264 {

enum NalType : uint8_t {
  kNalSlice = 1,
  kNalSliceA = 2,  // data partitions (Extended profile only)
  kNalSliceB = 3,
  kNalSliceC = 4,
  kNalIdr = 5,
  kNalSei = 6,
  kNalSps = 7,
  kNalPps = 8,
  kNalAud = 9,
  kNalEndOfSequence = 10,
  kNalEndOfStream = 11,
  kNalFiller = 12,
};
const char* nal_type_name(int type);

// One NAL unit inside a buffer: header byte + payload, still escaped. Points
// into the buffer it was found in.
struct NalUnit {
  const uint8_t* data = nullptr;  // the header byte
  size_t size = 0;                // header + payload
  size_t offset = 0;              // of the header byte in the scanned buffer
  int start_code = 0;             // 3 or 4: the bytes in front of it

  uint8_t header() const { return data[0]; }
  bool forbidden_bit() const { return data[0] & 0x80; }
  int ref_idc() const { return data[0] >> 5 & 3; }
  int type() const { return data[0] & 0x1f; }
  bool is_slice() const { return type() == kNalSlice || type() == kNalIdr; }  // a picture ("VCL") unit
};

// Cut an Annex-B buffer at its start codes. Bytes before the first start code
// are ignored; zero bytes at the end of a unit belong to the next start code
// (trailing_zero_8bits, §B.1). Empty units are skipped.
std::vector<NalUnit> split_annex_b(const uint8_t* data, size_t size);

// Escaped payload -> RBSP: drop every 0x03 that follows 00 00.
// `removed` (optional) receives how many were dropped.
Bytes unescape_rbsp(const uint8_t* data, size_t size, size_t* removed = nullptr);
// RBSP -> escaped payload: what an encoder does (Step 28). Also appends 0x03
// if the result would end in 0x00 (a unit must not end with a zero byte).
Bytes escape_rbsp(const uint8_t* data, size_t size);

// The RBSP of a unit, without its header byte: ready for a BitReader.
inline Bytes nal_rbsp(const NalUnit& n, size_t* removed = nullptr) {
  return n.size > 1 ? unescape_rbsp(n.data + 1, n.size - 1, removed) : Bytes{};
}

}  // namespace wr::h264
