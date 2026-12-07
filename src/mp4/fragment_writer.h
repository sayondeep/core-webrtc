// fragment_writer.h — Step C1.9: write one moof + mdat (a CMAF chunk).
//
// Frames go in one by one, each with its DECODE TIME in the track's timescale
// (a capture timestamp). finish() then writes:
//
//   moof
//     mfhd   sequence number
//     traf
//       tfhd   track id; default-base-is-moof; defaults for this fragment
//       tfdt   decode time of the first frame
//       trun   one row per frame
//   mdat     the frames, back to back
//
// Three rules from the reading steps, built in:
//
//  1. Times come from ONE source (C1.5). A frame's duration is the next
//     frame's time minus its own; the last frame's duration needs the time of
//     the frame that FOLLOWS the fragment, which the caller passes to
//     finish(). That frame's time is also the next fragment's tfdt — so
//     "tfdt = previous tfdt + sum of durations" holds by construction. No gaps.
//
//  2. One default instead of a column (C1.3). The usual fragment is one
//     keyframe followed by P frames: flags "P frame" go into tfhd as the
//     default, the keyframe's flags into the trun header (first-sample-flags).
//     If all frames last the same, the duration becomes a tfhd default too.
//     Only what differs per frame is written per frame.
//
//  3. The data offset counts from the first byte of the moof to the first
//     byte of the mdat payload: moof size + 8. It is known only after the
//     moof is written — one more value to patch.
//
// One fragment's frames are held in memory until finish(). Cutting a segment
// into several smaller moof + mdat ("chunks") to bound that is C1.10.
//
// No B-frames: decode order = display order (the P4's encoder is Baseline),
// so the trun has no composition-offset column. It is version 1 all the same
// (C1.15c): CMAF 3rd edition §9.2.1 asks video for trun v1 or an edit list.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::mp4 {

class FragmentWriter {
 public:
  explicit FragmentWriter(uint32_t track_id) : track_id_(track_id) {}

  // One frame: an MP4 sample (length-prefixed NAL units, see annex_b_to_sample)
  // and when it is decoded, in timescale ticks. Times must increase.
  bool add(const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, std::string* error = nullptr);

  bool empty() const { return frames_.empty(); }
  size_t frames() const { return frames_.size(); }
  size_t media_bytes() const { return media_.size(); }
  uint64_t first_time() const { return frames_.empty() ? 0 : frames_.front().time; }

  // Appends moof + mdat to `out` and empties the writer.
  // `end_time`: decode time of the frame that follows this fragment (it gives
  // the last frame its duration). At the very end of a recording, where
  // nothing follows: last time + the previous frame's duration is the usual choice.
  bool finish(uint32_t sequence, uint64_t end_time, Bytes& out, std::string* error = nullptr);

  // The same in two pieces, for a caller that sends bytes on as they are made
  // (C1.10): finish_header() appends the moof and the 8-byte mdat header only;
  // the frames follow from media(), without being copied; then clear().
  bool finish_header(uint32_t sequence, uint64_t end_time, Bytes& out, std::string* error = nullptr);
  const Bytes& media() const { return media_; }
  void clear();

 private:
  struct Frame {
    uint64_t time;
    uint32_t size;
    bool keyframe;
  };
  uint32_t track_id_;
  std::vector<Frame> frames_;
  Bytes media_;  // the frames, back to back: the mdat payload
};

}  // namespace wr::mp4
