// mpd.h — Step C1.7: the DASH manifest, "MPD" (ISO/IEC 23009-1 §5).
//
// An MPD is XML with four levels:
//
//   MPD                         finished ("static") or live ("dynamic"), total duration
//    └─ Period                  a stretch of time
//        └─ AdaptationSet       one kind of content: the video, the audio
//            └─ Representation  one version of it: 320x180 at 254 kbit/s
//
// A player picks ONE Representation per AdaptationSet and may switch between
// the Representations of a set while playing.
//
// Unlike an HLS playlist, an MPD usually does not list segments. A
// SegmentTemplate gives a RULE, and the player computes URLs and times:
//
//   media="$RepresentationID$/seg_$Number$.m4s"   $...$ are replaced
//
// with the times given in one of two ways:
//
//   duration="120" timescale="30"       every segment lasts 120/30 = 4 s;
//                                       segment N starts at (N - startNumber) * 4 s
//
//   <SegmentTimeline>                   the real durations, run-length coded:
//     <S t="0" d="360180" r="2"/>       3 segments of 360180 ticks from t = 0
//     <S d="359640"/>                   then one of 359640
//   </SegmentTimeline>
//
// The fixed form suits content encoded offline. A camera's segments run from
// keyframe to keyframe with real capture times, and a clip ends when it ends:
// it needs the timeline. Matter requires it for a finished recording.
//
// SegmentTemplate may sit on the Period, the AdaptationSet or the
// Representation; an inner one overrides the outer one attribute by attribute.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wr::dash {

// "PT634.566S", "PT1H2M3S", "P1DT12H" -> seconds (ISO 8601; no years or months).
std::optional<double> parse_duration(std::string_view text);

struct TimelineEntry {  // <S t= d= r=>
  bool has_t = false;
  uint64_t t = 0;   // start, in timescale ticks; without it: where the previous entry ended
  uint64_t d = 0;   // duration of one segment
  int64_t r = 0;    // this many MORE segments of the same duration; -1 = up to the next entry / the end
};

struct SegmentTemplate {
  bool present = false;
  std::string media;           // URL pattern of the media segments
  std::string initialization;  // URL pattern of the init segment
  uint64_t timescale = 1;      // ticks per second for duration, t and d
  uint64_t duration = 0;       // fixed segment duration; 0 when a timeline is used
  uint64_t start_number = 1;   // $Number$ of the first segment
  uint64_t presentation_time_offset = 0;  // the media time that is "0" of the Period
  std::vector<TimelineEntry> timeline;
};

struct Representation {
  std::string id;
  std::string mime_type;  // "video/mp4" — own, or inherited from the AdaptationSet
  std::string codecs;     // RFC 6381
  uint32_t bandwidth = 0;
  uint32_t width = 0, height = 0;
  SegmentTemplate segments;  // after inheritance
};

struct AdaptationSet {
  std::string content_type;  // "video", "audio" (from contentType, or the mimeType's first half)
  bool starts_with_keyframe = false;  // startWithSAP = 1 or 2 here, or on every Representation
                                      // (subsegmentStartsWithSAP when startWithSAP is absent)
  std::vector<Representation> representations;
};

struct Period {
  std::string id;
  bool has_start = false;  // a dynamic MPD needs Period@start; absent and 0 are not the same
  double start = 0;     // seconds
  double duration = 0;  // seconds; 0 = not known (live)
  std::vector<AdaptationSet> sets;
};

struct Mpd {
  bool dynamic = false;        // type="dynamic": live, the manifest is fetched again
  double duration = 0;         // mediaPresentationDuration, seconds; 0 = not given
  double min_buffer_time = 0;  // seconds a player should hold before it starts
  std::string profiles;
  // Live (dynamic) MPDs: where the timeline sits on the wall clock, and how often to refetch.
  std::string availability_start_time;  // xs:dateTime, UTC: "2026-12-03T10:15:30.250Z"
  std::string publish_time;
  double minimum_update_period = -1;    // seconds; -1 = absent: the MPD is never refetched
  double suggested_presentation_delay = -1;
  std::string utc_timing_scheme, utc_timing_value;  // the first <UTCTiming>
  std::string base_url;        // <BaseURL>: prefix for relative URLs
  std::vector<Period> periods;
};

std::optional<Mpd> parse_mpd(std::string_view text, std::string* error = nullptr);

// Replace the $...$ identifiers of a template:
//   $RepresentationID$  $Number$  $Time$  $Bandwidth$  $$ (a literal $)
// with an optional width, as printf writes it: $Number%05d$ -> 00042.
std::optional<std::string> expand_template(std::string_view pattern, const Representation& r, uint64_t number,
                                           uint64_t time, std::string* error = nullptr);

// One media segment, computed from the template.
struct SegmentRef {
  std::string url;      // relative, as the template gives it
  uint64_t number = 0;  // $Number$
  uint64_t time = 0;    // $Time$: start in timescale ticks (what the segment's tfdt holds)
  double start = 0;     // seconds from the start of the Period
  double duration = 0;  // seconds
};

// Every segment of a Representation. `period_duration` (seconds) ends a fixed-
// duration list and an open-ended timeline entry (r = -1); 0 = unknown.
std::optional<std::vector<SegmentRef>> list_segments(const Representation& r, double period_duration,
                                                     std::string* error = nullptr);

}  // namespace wr::dash
