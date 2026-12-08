// mpd_writer.h — Step C1.12: write DASH manifests (ISO/IEC 23009-1, DASH-IF IOP).
//
// Generic: nothing here is specific to Matter or any other upload protocol.
// Every choice a protocol may fix is a setting.
//
// One manifest (MPD) describes the segments of one track, in two possible
// TYPES and with two possible ways of giving the times:
//
//                     nominal duration                    timeline
//                     (SegmentTemplate@duration)          (SegmentTemplate/SegmentTimeline)
//
//   static            a finished recording whose          a finished recording: every
//   (finished)        segments all last about the same    segment's real start and duration
//
//   dynamic           live: the player computes from      live: the segments so far; the
//   (live)            the wall clock which segment        player must refetch the MPD to
//                     exists — no MPD updates needed      see new ones
//
// A protocol picks a combination. Matter's Push AV, for example, uploads a
// dynamic MPD with a nominal duration at the start and a static one with a
// timeline at the end (C1.15) — but that is its choice, not this writer's.
//
// What each part of the output is for:
//
//   MPD@profiles                  which DASH rules the MPD follows (default: the live
//                                 profile, for $Number$ / $Time$ templates)
//   MPD@type                      static or dynamic
//   MPD@mediaPresentationDuration static: the total length (from the segments, rounded UP)
//   MPD@availabilityStartTime     dynamic: the wall-clock time (UTC) of media time 0 —
//                                 the anchor every availability computation starts from
//   MPD@publishTime               when this version of the MPD was made
//   MPD@minimumUpdatePeriod       dynamic: refetch the MPD this often. Required: a dynamic MPD
//                                 that is never refetched and states no end would describe a
//                                 presentation that never ends (DASH-IF IOP; the writer refuses it)
//   Period id="0" start="PT0S"    one period; a dynamic MPD needs @start, and an @id
//                                 that stays the same across updates
//   AdaptationSet                 one kind of content: id, mimeType, segmentAlignment,
//                                 startWithSAP="1" (every segment starts with a keyframe)
//   Representation                this version of it: id, codecs, bandwidth, width, height
//   SegmentTemplate               timescale, initialization and media URL patterns,
//                                 startNumber, presentationTimeOffset (the media time of
//                                 the Period's start: the first segment's tfdt)
//   UTCTiming                     dynamic: where a player can read the true time (the DASH-IF
//                                 timing model requires one; e.g. http-head on the MPD's own
//                                 URL, which makes the player read the server's Date header)
//
// The nominal form only works while each segment starts within half a nominal
// duration of its slot  presentationTimeOffset + k × duration  (the DASH rule),
// because a player computes segment k's place from k alone. The writer checks
// the segments it was given and refuses the nominal form when they do not fit
// ("use a timeline"). A live MPD is written before its segments exist, so for
// it the caller must watch: see Segmenter::slots_skipped().
//
// The wall-clock times are INPUTS (milliseconds since 1970, UTC). The writer
// reads no clock: on a device the caller needs a synchronised clock (SNTP)
// before it can make a dynamic MPD that players will trust.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wr::dash {

// "2026-12-03T10:15:30.250Z" for a time in milliseconds since 1970-01-01 (UTC).
std::string format_date_time(int64_t unix_ms);
// "PT6.067S": an xs:duration in seconds with 3 decimals; `round_up` for totals that must cover the media.
std::string format_duration(uint64_t ticks, uint32_t timescale, bool round_up = false);

enum class MpdType { static_presentation, dynamic_presentation };
enum class SegmentTiming { nominal_duration, timeline };

struct MpdConfig {
  std::string profiles = "urn:mpeg:dash:profile:isoff-live:2011";
  uint32_t min_buffer_ms = 2000;      // MPD@minBufferTime (required by the schema)

  // The one track this writer describes.
  std::string adaptation_set_id = "0";
  std::string representation_id = "video";
  std::string mime_type = "video/mp4";
  // C1.25c: mimeType also on the Representation (the AdaptationSet keeps it), as FFmpeg writes it.
  // Valid either way; a receiver that reads only the Representation's own attributes needs it.
  bool mime_type_on_representation = false;
  std::string codecs;                 // RFC 6381: "avc1.42C01F"
  uint32_t bandwidth = 0;             // bits per second: the encoder's (peak) bitrate
  uint32_t width = 0, height = 0;     // 0 = not stated
  uint32_t frame_rate_milli = 0;      // frames per 1000 s: 30000 → frameRate="30"; 0 = not stated

  // Where the segments are. $RepresentationID$, $Number$, $Time$, $Bandwidth$ (with %0Nd).
  std::string initialization;         // "video/video.init"
  std::string media;                  // "video/segment_$Number$.m4s"
  uint32_t timescale = 90000;         // ticks per second of every time below and in the segments
  uint64_t start_number = 1;          // $Number$ of the first segment
  uint64_t presentation_time_offset = 0;  // the media time at the Period's start: the first tfdt
  uint64_t nominal_duration = 0;      // ticks; needed for SegmentTiming::nominal_duration
  // With a nominal duration and segments written: how far (ticks) a segment may start from its
  // nominal place. 0: half a duration, DASH's limit (a player still fetches the right segment
  // when it plays through). A player that SEEKS by the nominal places skips media up to that far
  // (C1.25c, dash.js): one frame keeps a nominal MPD exact enough to seek by.
  uint64_t nominal_max_offset = 0;

  // Live (dynamic) only.
  int64_t availability_start_ms = 0;  // UTC wall-clock time of the Period's start; required
  uint32_t minimum_update_period_ms = 0;        // how often players refetch the MPD; required (> 0)
  uint32_t suggested_presentation_delay_ms = 0; // 0 = absent: the player chooses its delay
  std::string utc_timing_scheme = "urn:mpeg:dash:utc:http-iso:2014";  // or http-head, http-xsdate, direct
  std::string utc_timing_value;       // the time source (a URL, relative to the MPD allowed); empty = no UTCTiming

  // C1.15c. The media times count from 1970-01-01T00:00:00Z (an epoch timeline,
  // DASH-IF Ingest §6.2: availabilityStartTime "SHOULD be set to 1970-01-01T00:00:00Z
  // (Unix epoch) and the period @start to PT0S"), and the segments are numbered
  // after their slot: segment N starts at N × nominal_duration. A DYNAMIC MPD then
  // says availabilityStartTime 1970, presentationTimeOffset 0, and — with one
  // nominal duration — startNumber 0, so a player computes N from the clock alone;
  // a timeline lists the segments from start_number (the first one's N) as usual.
  // availability_start_ms is not used. A STATIC MPD is unchanged: its Period
  // starts at presentation_time_offset (the first segment), not 56 years earlier.
  bool epoch_timeline = false;
};

class MpdWriter {
 public:
  explicit MpdWriter(const MpdConfig& config) : config_(config) {}

  // A finished segment: its first decode time (its tfdt) and duration, in ticks.
  // False if it starts before the previous one ends (segments may not overlap)
  // or lasts no time. A start after the previous end is a gap; the timeline says so.
  bool add_segment(uint64_t start, uint64_t duration);
  size_t segments() const { return segments_.size(); }
  // C1.23b: only the first `n` segments stay (a recording cut short names only what arrived).
  void keep_first(size_t n) {
    if (n < segments_.size()) segments_.resize(n);
  }

  // The MPD as text. `publish_ms`: when this version is published (UTC ms); 0 = not stated
  // (allowed for static only). False (and why) for a combination that cannot be written:
  // a dynamic MPD without availability_start_ms, minimum_update_period_ms or publish_ms;
  // a nominal duration of 0, or segments too far from their nominal slots; a static MPD
  // with no segment; a config without codecs, bandwidth or URL patterns.
  bool write(MpdType type, SegmentTiming timing, int64_t publish_ms, std::string& out, std::string* error = nullptr) const;

 private:
  struct Segment {
    uint64_t start, duration;
  };
  MpdConfig config_;
  std::vector<Segment> segments_;
};

}  // namespace wr::dash
