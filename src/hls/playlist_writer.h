// playlist_writer.h — Step C1.11: write the HLS playlists of a recording.
//
// Matter's Push AV ("HLS Upload Deviations") fixes what is uploaded, in order:
//
//   1. session_N/index.m3u8            the MULTIVARIANT playlist: one line pair per video
//                                      track (bitrate, codecs, size) — the server counts
//                                      its EXT-X-STREAM-INF / EXT-X-MEDIA lines to know
//                                      how many tracks will follow
//   2. session_N/<track>/index.m3u8    the INITIAL media playlist: says EVENT, and has
//                                      no segments and no ENDLIST
//   3. session_N/<track>/<track>.init  the init segment
//   4. each segment, with the header   X-EXTINF-duration: 4.00000
//   5. session_N/<track>/index.m3u8    the FINAL media playlist: every segment, then
//                                      #EXT-X-ENDLIST as its last line
//
// Between 2 and 5 the camera uploads no playlist: the SERVER appends the two
// lines per segment itself, from the X-EXTINF-duration header. growing() is
// that in-between text — what a viewer of the live clip is served — for our
// own tests and players.
//
// EVENT is HLS's name for a playlist that only ever grows at the end; a player
// may keep everything it has. It stays EVENT when ENDLIST is added.
//
// Durations are written from ticks with integer arithmetic, to 5 decimal
// places as in the spec's example: at 90000 ticks/s the text is within 5 µs
// of the true value. EXTINF and X-EXTINF-duration use the same function, so
// they cannot disagree.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wr::hls {

// "4.00000" for 360000 ticks at 90000 per second. Rounded to the nearest 10 µs.
std::string format_duration(uint64_t ticks, uint32_t timescale);

// ----------------------------------------------------------------- media playlist
struct MediaPlaylistConfig {
  std::string init_uri;          // relative to the playlist: "video.init"
  uint32_t timescale = 90000;    // of the durations given to add_segment
  uint32_t target_duration = 4;  // whole seconds: SegmentDuration, rounded up
  uint64_t media_sequence = 1001;  // number of the first segment
};

class MediaPlaylistWriter {
 public:
  explicit MediaPlaylistWriter(const MediaPlaylistConfig& config) : config_(config) {}

  // A finished segment. `uri` is relative to the playlist: "segment_1001.m4s".
  // False for a URI that cannot stand on a playlist line, or a duration of 0.
  bool add_segment(const std::string& uri, uint64_t duration_ticks);

  std::string initial() const;  // upload 2: EVENT, nothing else
  std::string growing() const;  // the segments so far, no ENDLIST: what the server keeps while the clip runs
  std::string final() const;    // upload 5: every segment, then ENDLIST

  size_t segments() const { return segments_.size(); }
  // A segment came out longer than the target duration (after rounding, as
  // RFC 8216 §4.3.3.1 counts). The playlists then state the larger value —
  // but HLS forbids changing it while a playlist is live: the SegmentDuration
  // setting does not fit the encoder's keyframe interval.
  bool target_exceeded() const { return target_exceeded_; }

 private:
  struct Segment {
    std::string uri;
    uint64_t ticks;
  };
  std::string write(bool with_segments, bool ended) const;

  MediaPlaylistConfig config_;
  std::vector<Segment> segments_;
  uint32_t longest_ = 0;  // rounded seconds
  bool target_exceeded_ = false;
};

// ----------------------------------------------------------------- multivariant playlist
struct VariantStream {
  std::string uri;             // relative to the session folder: "video/index.m3u8"
  uint32_t bandwidth = 0;      // peak bits per second: the encoder's configured bitrate
  std::string codecs;          // RFC 6381: "avc1.42C01F"
  uint32_t width = 0, height = 0;
  uint32_t frame_rate_milli = 0;  // frames per 1000 seconds: 30000 = "30.000"; 0 = not stated
};

// Upload 1. False if a variant lacks a URI, a bandwidth or a codec string.
bool write_multivariant_playlist(const std::vector<VariantStream>& variants, std::string& out, std::string* error = nullptr);

}  // namespace wr::hls
