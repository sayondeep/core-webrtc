// playlist.h — Step C1.6: HLS playlists (RFC 8216 §4).
//
// HLS describes a stream with text files (.m3u8), on two levels:
//
//   MASTER playlist    which versions of the stream exist (bitrate, size, codecs),
//                      each pointing to a
//   MEDIA playlist     the segments of one version: where the init segment is
//                      (EXT-X-MAP), then per segment its duration (EXTINF) and URL
//
// One line is one thing: a tag (starts with #EXT), a URL, or a comment (#...).
// A tag has a value after ':' — a number, or an ATTRIBUTE LIST:
//
//   #EXT-X-STREAM-INF:BANDWIDTH=541052,CODECS="avc1.640015,mp4a.40.2",RESOLUTION=480x270
//
// comma-separated NAME=value, where a quoted value may itself contain commas.
//
// A media playlist has NO start times. A segment's place on the timeline is
// the sum of the EXTINF durations before it — which the tfdt inside the
// segment must agree with. The player trusts the playlist to decide WHAT to
// fetch, and the tfdt to decide WHERE it plays (C1.4).
//
// Live vs finished is one line: a playlist without #EXT-X-ENDLIST is still
// growing, and the player fetches it again every target duration.
//
// The recorder writes these files (C1.11); this reader is how its tests, and
// we, check them.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wr::hls {

// NAME=value pairs of one tag, in order; quotes removed from quoted values.
using Attributes = std::vector<std::pair<std::string, std::string>>;
std::optional<Attributes> parse_attributes(std::string_view text);
const std::string* find(const Attributes& a, std::string_view name);

// "274201@719": 274201 bytes starting at offset 719 of the URL.
struct ByteRange {
  uint64_t length = 0;
  uint64_t offset = 0;
};

// ----------------------------------------------------------------- master
struct Variant {  // #EXT-X-STREAM-INF + the URL on the next line
  std::string uri;
  uint32_t bandwidth = 0;          // peak bits per second: what the player compares with its download speed
  uint32_t average_bandwidth = 0;
  std::string codecs;              // RFC 6381, e.g. "avc1.640015,mp4a.40.2"
  uint32_t width = 0, height = 0;
  double frame_rate = 0;
  std::string audio;               // GROUP-ID of its audio renditions, if audio is separate
};

struct Rendition {  // #EXT-X-MEDIA: an alternative track (audio, subtitles)
  std::string type, group, name, language, uri;
  bool is_default = false;
};

struct MasterPlaylist {
  int version = 1;
  bool independent_segments = false;
  std::vector<Variant> variants;
  std::vector<Rendition> renditions;
};

// ----------------------------------------------------------------- media
struct Segment {
  std::string uri;
  double duration = 0;             // EXTINF, seconds
  double start = 0;                // sum of the durations before it (not in the file)
  uint64_t sequence = 0;           // EXT-X-MEDIA-SEQUENCE + its position
  std::optional<ByteRange> range;  // EXT-X-BYTERANGE
  bool discontinuity = false;      // EXT-X-DISCONTINUITY before it: timestamps restart here
  bool gap = false;                // EXT-X-GAP: listed, but not available
};

struct MediaPlaylist {
  int version = 1;
  uint32_t target_duration = 0;    // no segment is longer than this (rounded to whole seconds)
  uint64_t media_sequence = 0;     // number of the first segment listed
  std::string type;                // "VOD", "EVENT" or empty
  bool independent_segments = false;
  bool ended = false;              // EXT-X-ENDLIST: nothing will be added
  std::string map_uri;             // EXT-X-MAP: the init segment (empty for MPEG-TS streams)
  std::optional<ByteRange> map_range;
  std::vector<Segment> segments;

  double duration() const { return segments.empty() ? 0 : segments.back().start + segments.back().duration; }
};

// A playlist is one or the other, never both.
bool is_master(std::string_view text);
std::optional<MasterPlaylist> parse_master(std::string_view text, std::string* error = nullptr);
std::optional<MediaPlaylist> parse_media(std::string_view text, std::string* error = nullptr);

}  // namespace wr::hls
