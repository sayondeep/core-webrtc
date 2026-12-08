// playlist_writer.h — Step C1.11: write HLS playlists (RFC 8216 §4).
//
// Generic: nothing here is specific to Matter or any other upload protocol.
// Every choice a protocol may fix is a setting with the standard default.
//
// A MEDIA playlist describes the segments of one track:
//
//   header        version, target duration, first sequence number, playlist
//                 type, EXT-X-MAP (the init segment)
//   per segment   #EXTINF:<seconds>,   then its URI
//   at the end    #EXT-X-ENDLIST       (nothing will be added)
//
// It is written in three states, each the previous one with lines added at
// its end (initial = header only; growing = the segments so far; final = all
// segments + ENDLIST). Which of them a protocol uploads, and when, is the
// protocol's business: Matter's Push AV (C1.15) uploads the initial and the
// final one and lets its server write the growing one; a plain web server
// would serve growing() after every segment.
//
// The playlist TYPE (EXT-X-PLAYLIST-TYPE) is a setting because RFC 8216 gives
// three meanings and protocols choose differently:
//
//   none    no tag: the playlist may change in any way — e.g. a sliding live window
//   EVENT   segments are only ever added at the end; a player may keep everything
//   VOD     the playlist will never change
//
// A playlist that may still grow cannot honestly be VOD, which is why the
// final type is a separate setting: "none while growing, VOD when complete" is
// a combination some receivers ask for (Matter's reference server does, after
// an earlier revision of the spec); "EVENT throughout" is what the current
// Matter spec asks for, and fits RFC 8216 §6.2.1, which lets a playlist that
// is being updated only gain lines at its end — not a new tag in its header.
//
// Durations are written from ticks with integer arithmetic, to 5 decimal
// places: at 90000 ticks/s within 5 µs of the true value. Anything that
// repeats a segment's duration elsewhere (such as an upload header) should use
// format_duration() too, so the two cannot disagree.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wr::hls {

// "4.00000" for 360000 ticks at 90000 per second. Rounded to the nearest 10 µs.
std::string format_duration(uint64_t ticks, uint32_t timescale);

// ----------------------------------------------------------------- media playlist
enum class PlaylistType { none, event, vod };

struct MediaPlaylistConfig {
  std::string init_uri;            // EXT-X-MAP, relative to the playlist: "video.init"
  uint32_t timescale = 90000;      // of the durations given to add_segment
  uint32_t target_duration = 4;    // whole seconds: the segment duration, rounded up
  uint64_t media_sequence = 0;     // number of the first segment (RFC 8216 default: 0)
  PlaylistType type = PlaylistType::event;        // in initial() and growing()
  PlaylistType final_type = PlaylistType::event;  // in final()
};

class MediaPlaylistWriter {
 public:
  explicit MediaPlaylistWriter(const MediaPlaylistConfig& config) : config_(config) {}

  // A finished segment. `uri` is relative to the playlist: "segment_1001.m4s".
  // False for a URI that cannot stand on a playlist line, or a duration of 0.
  bool add_segment(const std::string& uri, uint64_t duration_ticks);

  std::string initial() const;  // the header only: no segment yet
  std::string growing() const;  // the segments so far, no ENDLIST
  std::string final() const;    // every segment, then ENDLIST

  size_t segments() const { return segments_.size(); }
  // C1.23b: only the first `n` segments stay (a recording cut short names only what arrived).
  void keep_first(size_t n) {
    if (n < segments_.size()) segments_.resize(n);
  }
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
  std::string write(bool with_segments, bool ended, PlaylistType type) const;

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

// One EXT-X-STREAM-INF + URI per stream. False if a stream lacks a URI, a
// bandwidth or a codec string.
bool write_multivariant_playlist(const std::vector<VariantStream>& variants, std::string& out, std::string* error = nullptr);

}  // namespace wr::hls
