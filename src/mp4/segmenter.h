// segmenter.h — Step C1.10: cut a stream of frames into CMAF segments and chunks.
//
// Two settings, here with the names and limits of Matter's Push AV
// (CMAFContainerOptionsStruct) — the same two any segmenter has:
//
//   SegmentDuration   milliseconds, 500–65500; a multiple of the video's
//                     keyframe interval; 4000 recommended
//   ChunkDuration     milliseconds, at most SegmentDuration / 2; 0 = no chunks;
//                     1/2, 1/4 or 1/8 of the segment recommended
//
// A SEGMENT is what one URL names (segment_1001.m4s). It must start with a
// keyframe, so it can only end where the next keyframe begins:
//
//   a keyframe arrives, and the segment is SegmentDuration old  ->  new segment
//
// Why chunks. A moof comes BEFORE its mdat and lists every frame's size, so
// nothing of a moof + mdat can be sent until its last frame is in. With one
// moof per 4 s segment the recorder holds 4 s of video and the upload starts
// 4 s late. A CHUNK is a smaller moof + mdat inside the segment — it needs no
// keyframe, only the first chunk of a segment has one:
//
//   segment_1001.m4s:   styp | moof mdat | moof mdat | moof mdat | moof mdat
//                             chunk 1      chunk 2     chunk 3     chunk 4
//                             keyframe…    P frames…
//
// With 1 s chunks the recorder holds 1 s of video and the bytes of a segment
// leave while it is still being recorded. The price is one more moof per chunk.
//
// Every byte goes to a SegmentSink the moment it exists; the segmenter never
// holds more than the chunk it is filling.
//
// Where a segment ends: on a fixed GRID, not "SegmentDuration after the last
// cut". Segment boundaries are due at  first_start + k × SegmentDuration,  and
// a segment ends at the first keyframe at or after its boundary. Measuring
// from the previous cut would let every overshoot add up: with keyframes every
// 1.5 s and 4 s segments, segment 5 would start at 18 s instead of 16 s, half a
// segment off. A DASH player that computes "time 17 s → segment 5" from a fixed
// segment duration (SegmentTemplate@duration) would then fetch the wrong piece,
// and DASH allows a boundary to sit at most half a segment off its nominal
// place. On the grid, segments vary (4.5, 4.5, 3.0, 4.5 s) but average exactly
// SegmentDuration and stay within one keyframe interval of the grid.
//
// Real cameras count FRAMES between keyframes, not milliseconds: at 29.97 or
// 30.03 fps a "1 s" keyframe interval is 1.001 s or 0.999 s. A keyframe that
// comes up to 5 % before its boundary still ends the segment; otherwise a 4 s
// segment would run to 8 s because its keyframe arrived at 3.996 s. (With the
// grid, every ~50th such segment is one keyframe interval longer, catching up.)

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "core/bytes.h"
#include "mp4/fragment_writer.h"

namespace wr::mp4 {

struct SegmenterConfig {
  uint32_t track_id = 1;
  uint32_t timescale = 90000;      // must be the init segment's
  uint32_t segment_ms = 4000;      // SegmentDuration
  uint32_t chunk_ms = 0;           // ChunkDuration; 0 = one moof + mdat per segment
  uint64_t first_segment = 1;      // number of the first segment (Matter's Push AV sets 1001)
  bool styp = true;                // start every segment with a styp box
};

// What is known about a segment once it is complete.
struct SegmentInfo {
  uint64_t number = 0;       // segment_<number>.m4s
  uint64_t start = 0;        // decode time of its first frame, in ticks (= its first tfdt)
  uint64_t duration = 0;     // ticks — what EXTINF and <S d=> must say
  size_t bytes = 0;
  uint32_t chunks = 0;       // moof + mdat pairs
  uint32_t frames = 0;
  // Which slot of the grid (first start + k × SegmentDuration) this segment starts in.
  // Numbers count segments; slots count SegmentDurations. They stay equal as long as the
  // keyframe interval divides SegmentDuration. A missed keyframe, or a keyframe interval
  // longer than a segment, makes a segment span two slots, and from then on
  // number - first_segment < slot: a DASH manifest that gives one nominal duration
  // (SegmentTemplate@duration) then points players at the wrong segments. Numbers cannot
  // skip to follow (HLS and Matter's server require them consecutive); a timeline cannot
  // go wrong this way. See Segmenter::slots_skipped().
  uint64_t slot = 0;
};

class SegmentSink {
 public:
  virtual ~SegmentSink() = default;
  virtual void on_segment_start(uint64_t number, uint64_t start) = 0;
  virtual void on_bytes(const uint8_t* data, size_t size) = 0;   // in order; valid only during the call
  virtual void on_segment_end(const SegmentInfo& info) = 0;
};

class Segmenter {
 public:
  // False (and why) for settings the spec does not allow.
  static bool validate(const SegmenterConfig& config, std::string* error = nullptr);

  Segmenter(const SegmenterConfig& config, SegmentSink& sink);

  // One frame (an MP4 sample) with its decode time in ticks. The first frame
  // must be a keyframe. May close a chunk or a segment before taking the frame.
  bool push(const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, std::string* error = nullptr);

  // The recording ends: `end_time` gives the last frame its duration. One
  // Segmenter writes one recording; make a new one for the next.
  bool finish(uint64_t end_time, std::string* error = nullptr);

  // The most video the segmenter has ever held at once, in bytes.
  size_t peak_buffered() const { return peak_; }
  // Grid slots no segment started in so far (see SegmentInfo::slot). 0 while numbers and slots agree.
  uint64_t slots_skipped() const { return skipped_; }

 private:
  bool close_chunk(uint64_t end_time, std::string* error);
  void end_segment(uint64_t end_time);
  void emit(const uint8_t* data, size_t size);

  SegmenterConfig config_;
  SegmentSink& sink_;
  FragmentWriter chunk_;
  Bytes header_;             // one moof at a time
  uint64_t segment_ticks_, chunk_ticks_, tolerance_;
  bool started_ = false;
  uint64_t last_time_ = 0;
  uint64_t next_chunk_at_ = 0;
  uint64_t grid_start_ = 0;  // the first segment's start: the grid's origin
  uint64_t boundary_ = 0;    // where the current segment is due to end (a grid point)
  uint32_t sequence_ = 0;    // mfhd: counts every moof of the track
  SegmentInfo segment_;
  size_t peak_ = 0;
  uint64_t skipped_ = 0;
};

}  // namespace wr::mp4
