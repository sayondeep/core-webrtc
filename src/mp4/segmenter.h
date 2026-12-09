// segmenter.h — Step C1.10: cut a stream of frames into CMAF segments and chunks (C1.15c: what DASH-IF ingest adds).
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
//
// Step C1.15c — what DASH-IF Live Media Ingest asks of the segments (all off
// by default; the ingest session, src/ingest, turns them on):
//
//   prft before every moof   "this frame was captured at this wall-clock time"
//                            (ProducerReferenceTimeBox, ISO/IEC 14496-12 §8.16.5):
//
//       00 00 00 20 'prft' 01 00 00 18   32 bytes, version 1, flags 24 = "captured"
//       00 00 00 01                      the track it refers to
//       83 aa 7e 81 80 00 00 00          NTP time: seconds since 1900 . fraction (here 1970 + 1.5 s)
//       00 00 00 00 00 02 0f 58          media time of the moof's first frame (its tfdt)
//
//                            Ingest §6.2: "all segments SHALL include a prft box". One
//                            before EVERY moof, as ffmpeg and GPAC write it: the box
//                            refers to the moof that follows it.
//   styp cmfl before a later chunk   Ingest §6.3: a chunk that is not the first of its
//                            fragment SHOULD be marked, so a receiver tells it from a
//                            fragment (only the first chunk starts with a keyframe).
//   a grid from a fixed origin       Ingest §6.9: with media time 0 = 1970-01-01 (an
//                            epoch timeline), segment boundaries fall at K × SegmentDuration
//                            for everyone: two encoders cut — and number — the same segments.
//
// The segment layout then:  styp | prft moof mdat | styp(cmfl) prft moof mdat | ...
//
// Marking the LAST segment (brand lmsg): SegmentInfo::last says which one it
// was, and whoever still holds the whole segment adds the brand to its first
// styp (add_segment_brand()). For a segment that is sent while being made, the
// segmenter writes it in-band instead (last_brand_in_band, C1.18b).

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "mp4/fragment_writer.h"

namespace wr::mp4 {

struct SegmenterConfig {
  uint32_t track_id = 1;
  uint32_t timescale = 90000;      // must be the init segment's
  uint32_t segment_ms = 4000;      // SegmentDuration
  uint32_t chunk_ms = 0;           // ChunkDuration; 0 = one moof + mdat per segment
  // How early a keyframe may come and still start the next segment (its grid point counts as
  // reached). 0: a twentieth of a segment. C1.25c: with keyframes asked for at every grid point
  // (RecorderConfig::keyframe_every_ms) set it to about a frame and a half, so a keyframe made for
  // another reason (a viewer's request) shortly before the grid point does not cut the segment early.
  uint32_t early_keyframe_ms = 0;
  uint64_t first_segment = 1;      // number of the first segment (Matter's Push AV sets 1001)
  bool styp = true;                // start every segment with a styp box

  // C1.15c. A pair of times that are the same moment: a media time (ticks) and
  // the wall-clock time it was captured (microseconds since 1970, UTC). Set: a
  // prft box before every moof, with the wall-clock time of the moof's first
  // frame, counted from this pair. One pair for the whole recording, so the
  // times are consistent by construction (prft flag 8) — and the capture time
  // if the pair is one (flag 16): flags 24, which players read as "captured".
  struct WallClock {
    uint64_t media_time = 0;
    int64_t unix_us = 0;
  };
  std::optional<WallClock> prft;
  uint32_t prft_flags = 24;

  // A styp with brand cmfl before every chunk but a segment's first (needs `styp`).
  bool chunk_styp = false;

  // C1.25c. An unchunked segment (chunk_ms 0) starts with a sidx — the segment index: the
  // segment's duration, its size and that it starts with a keyframe — and says so with the styp
  // brand msix. ISO 14496-12 §8.16.3; optional in CMAF, written by FFmpeg's DASH muxer (+dash).
  // Off by default; for receivers that read a segment's duration from its index instead of its
  // fragments (some refuse a segment without one). The segment is whole before its first byte
  // leaves (one moof holds every frame), so its size and duration are known. A chunked segment
  // leaves while it is being made: no index (its total is not known when the first chunk goes).
  // The prft goes BEFORE the index, so the moof follows the index directly (first_offset 0, as
  // FFmpeg writes it): a reader that assumes so still reads it right. DASH-IF only asks prft
  // before its moof.
  //   styp | prft | sidx | moof | mdat
  bool index = false;

  // C1.18b. The recording's last chunk carries brand lmsg in its styp: the segment's own
  // when that is still to be written (a one-chunk last segment), else the last chunk's
  // cmfl styp (needs chunk_styp). For segments that are sent while being made: their
  // first styp has left when finish() comes. (Whole segments get lmsg in their FIRST
  // styp from whoever holds them: add_segment_brand().)
  bool last_brand_in_band = false;

  // Unset: the grid starts at the first frame. Set: at this media time (0 on an
  // epoch timeline) — the first segment then starts somewhere inside a slot and
  // ends at the next grid point (it is shorter), and it is numbered after its
  // slot: first_segment + slot. On an epoch timeline with first_segment 0 the
  // numbers are K = media time / SegmentDuration, the same for every encoder.
  std::optional<uint64_t> grid_origin;
};

// NTP's 64-bit timestamp (seconds since 1900-01-01 in the upper 32 bits, the
// fraction of a second in the lower 32) for a time in microseconds since 1970.
uint64_t ntp_timestamp(int64_t unix_us);

// Add a compatible brand to the styp a segment starts with ("lmsg" to mark the
// last segment). The box grows by 4 bytes; nothing else moves — every offset in
// a segment counts from its own moof. False if the segment does not start with
// a styp. A brand already there is not added twice.
bool add_segment_brand(Bytes& segment, const char (&brand)[5], std::string* error = nullptr);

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
  bool last = false;         // finish() ended it: the recording's last segment (lmsg)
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
  uint64_t slots_skipped() const { return drift_ > 0 ? uint64_t(drift_) : 0; }
  // Numbers and slots no longer agree, either way: slots skipped, or (after cut()) a
  // second segment started in the same slot.
  bool off_grid() const { return drift_ != 0; }

  // C1.15c2. The next keyframe starts a new segment even before its grid point
  // (real frames that come back after filler start a segment of their own).
  void cut() { cut_ = true; }
  // A keyframe at `time` would start a new segment (the grid point has come — or
  // nearly: up to 5 % early, see the top — or cut()).
  bool due(uint64_t time) const { return started_ && (cut_ || time + tolerance_ >= boundary_); }
  // The grid point the current segment is due to end at. (Filler, which makes its
  // own keyframes, puts them on the first frame at or after it — not early.)
  uint64_t next_boundary() const { return boundary_; }

  // The number the first segment gets if the recording starts at `first_time`.
  static uint64_t first_number(const SegmenterConfig& config, uint64_t first_time);
  static uint64_t early_ticks(const SegmenterConfig& config, uint64_t segment_ticks);

  // C1.18b. Add a brand to the current segment's styp (e.g. "slat"), as long as that is
  // not written yet — it goes out with the segment's first moof. False when it is too late.
  bool add_brand(const char (&brand)[5]);

 private:
  bool close_chunk(uint64_t end_time, bool last, std::string* error);
  void end_segment(uint64_t end_time);
  void emit(const uint8_t* data, size_t size);
  void write_prft(Bytes& out, uint64_t media_time) const;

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
  int64_t drift_ = 0;                         // slots passed minus numbers used
  uint64_t first_slot_ = 0, first_number_ = 0;  // where the recording started
  bool cut_ = false;
  bool styp_pending_ = false;        // the segment's styp is still to be written
  std::vector<std::string> brands_;  // ... with these extra brands
};

}  // namespace wr::mp4
