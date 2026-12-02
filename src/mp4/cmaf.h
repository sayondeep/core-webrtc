// cmaf.h — Step C1.5: is this fragmented MP4 a CMAF track? (ISO/IEC 23000-19 §7)
//
// CMAF is not a new format. It is a set of RULES on fragmented MP4, chosen so
// that the same segment files can be served by both HLS and DASH. Its names
// for the pieces:
//
//   CMAF header     ftyp + moov (empty sample tables, mvex)      = the init segment
//   CMAF chunk      one moof + mdat
//   CMAF fragment   one or more chunks; the FIRST frame is a keyframe
//   CMAF segment    one or more fragments, addressed by one URL
//   CMAF track      a header + all segments of ONE track (video and audio
//                   are separate tracks, in separate files)
//
// The input is the header followed by any number of segments, as ONE buffer.
// Separate files (init.mp4, seg_1.m4s, ...) are simply concatenated first:
// that the result is a valid MP4 is the very idea of CMAF.
//
// The check covers the structure rules a writer gets wrong most easily. It is
// our conformance test for our own writer (C1.8 onwards) until a Matter server
// reads the upload.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace wr::mp4 {

enum class Verdict {
  pass,
  fail,  // breaks a CMAF rule
  note,  // legal, but worth knowing
};

struct CmafFinding {
  const char* id;      // short name of the rule, for tests: "brand", "tfdt", ...
  Verdict verdict;
  std::string rule;    // the rule, in words
  std::string detail;  // what was found; for a failure: where, and the values
};

struct CmafReport {
  std::vector<CmafFinding> findings;
  size_t fragments = 0;  // moof boxes that start with a keyframe
  size_t chunks = 0;     // further moof boxes inside a fragment

  size_t failures() const;
  const CmafFinding* find(const char* id) const;
};

// nullopt (and a reason) when the input cannot be read as a fragmented MP4 at
// all; otherwise one finding per rule.
std::optional<CmafReport> check_cmaf(const uint8_t* data, size_t size, std::string* error = nullptr);

}  // namespace wr::mp4
