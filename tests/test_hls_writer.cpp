// Step C1.11 — writing HLS playlists (src/hls/playlist_writer.h). Everything
// written is read back with the C1.6 reader, and checked against the rules of
// Matter's "HLS Upload Deviations".

#include <string>
#include <vector>

#include "core/bytes.h"
#include "hls/playlist.h"
#include "hls/playlist_writer.h"
#include "mp4/segmenter.h"
#include "test.h"

using namespace wr;
using namespace wr::hls;

TEST(hls_durations_are_written_from_ticks_without_floating_point) {
  CHECK_EQ(format_duration(360000, 90000), "4.00000");  // the spec's example: X-EXTINF-duration: 4.00000
  CHECK_EQ(format_duration(359640, 90000), "3.99600");  // 120 frames at 30.03 fps
  CHECK_EQ(format_duration(61966, 30000), "2.06553");   // Chrome's first two GOPs: 2.065533... s
  CHECK_EQ(format_duration(1, 90000), "0.00001");       // one tick = 11.1 µs
  CHECK_EQ(format_duration(3, 1000), "0.00300");        // leading zeros of the fraction are kept
  CHECK_EQ(format_duration(89999, 90000), "0.99999");
  CHECK_EQ(format_duration(0, 90000), "0.00000");
  // A day of 90 kHz ticks: no overflow, no exponent.
  CHECK_EQ(format_duration(uint64_t(86400) * 90000 + 45000, 90000), "86400.50000");
}

static MediaPlaylistConfig video_config() {
  MediaPlaylistConfig c;
  c.init_uri = "video.init";
  c.media_sequence = 1001;  // as a Push AV upload numbers them; the default is 0
  return c;  // 90000 ticks/s, target 4 s, type EVENT (the default)
}

TEST(hls_initial_media_playlist_says_event_and_lists_nothing) {
  MediaPlaylistWriter w(video_config());
  std::string text = w.initial();
  CHECK_EQ(text,
           "#EXTM3U\n"
           "#EXT-X-VERSION:7\n"
           "#EXT-X-TARGETDURATION:4\n"
           "#EXT-X-MEDIA-SEQUENCE:1001\n"
           "#EXT-X-PLAYLIST-TYPE:EVENT\n"
           "#EXT-X-INDEPENDENT-SEGMENTS\n"
           "#EXT-X-MAP:URI=\"video.init\"\n");
  // What the Matter spec asks of this upload: the EVENT tag; no ENDLIST, EXTINF or segment lines.
  CHECK(text.find("#EXT-X-PLAYLIST-TYPE:EVENT") != std::string::npos);
  CHECK(text.find("EXT-X-ENDLIST") == std::string::npos);
  CHECK(text.find("EXTINF") == std::string::npos);

  std::string error;
  auto p = parse_media(text, &error);  // the C1.6 reader agrees
  CHECK_EQ(error, "");
  if (!p) return;
  CHECK(!p->ended);  // live: a player would fetch it again
  CHECK_EQ(p->type, "EVENT");
  CHECK_EQ(p->map_uri, "video.init");
  CHECK(p->segments.empty());
}

TEST(hls_final_media_playlist_lists_every_segment_and_ends) {
  MediaPlaylistWriter w(video_config());
  CHECK(w.add_segment("segment_1001.m4s", 360000));
  CHECK(w.add_segment("segment_1002.m4s", 360360));  // 4.004 s: the camera's own idea of 4 s
  CHECK(w.add_segment("segment_1003.m4s", 183000));  // the clip ended after 2.0333 s more
  CHECK_EQ(w.segments(), size_t(3));
  CHECK(!w.target_exceeded());

  std::string text = w.final();
  CHECK_EQ(text,
           "#EXTM3U\n"
           "#EXT-X-VERSION:7\n"
           "#EXT-X-TARGETDURATION:4\n"
           "#EXT-X-MEDIA-SEQUENCE:1001\n"
           "#EXT-X-PLAYLIST-TYPE:EVENT\n"
           "#EXT-X-INDEPENDENT-SEGMENTS\n"
           "#EXT-X-MAP:URI=\"video.init\"\n"
           "#EXTINF:4.00000,\n"
           "segment_1001.m4s\n"
           "#EXTINF:4.00400,\n"
           "segment_1002.m4s\n"
           "#EXTINF:2.03333,\n"
           "segment_1003.m4s\n"
           "#EXT-X-ENDLIST\n");
  // #EXT-X-ENDLIST as the last line.
  CHECK(text.size() > 15 && text.substr(text.size() - 15) == "#EXT-X-ENDLIST\n");

  auto p = parse_media(text);
  CHECK(p.has_value());
  if (!p) return;
  CHECK(p->ended);
  CHECK_EQ(p->segments.size(), size_t(3));
  if (p->segments.size() != 3) return;
  CHECK_EQ(p->segments[0].sequence, uint64_t(1001));
  CHECK_EQ(p->segments[2].uri, "segment_1003.m4s");
  CHECK(p->segments[1].start == 4.0);
  CHECK(p->duration() > 10.0373 && p->duration() < 10.0374);

  // While the clip runs, the server holds the same lines without the last one.
  CHECK_EQ(w.growing() + "#EXT-X-ENDLIST\n", text);
  auto live = parse_media(w.growing());
  CHECK(live && !live->ended && live->segments.size() == 3);
  // And the initial playlist is still what it was.
  CHECK(w.initial().find("EXTINF") == std::string::npos);
}

TEST(hls_target_duration_is_compared_after_rounding) {
  MediaPlaylistWriter w(video_config());  // target 4
  CHECK(w.add_segment("a.m4s", 396000));  // 4.4 s rounds to 4: within the target
  CHECK(!w.target_exceeded());
  CHECK(w.final().find("#EXT-X-TARGETDURATION:4\n") != std::string::npos);

  // 4.5 s rounds to 5: longer than announced. A keyframe interval of 1.5 s under a 4 s
  // SegmentDuration does this (the spec forbids that setting). The playlist then tells the truth.
  CHECK(w.add_segment("b.m4s", 405000));
  CHECK(w.target_exceeded());
  CHECK(w.final().find("#EXT-X-TARGETDURATION:5\n") != std::string::npos);
  CHECK(parse_media(w.final()).has_value());  // and stays valid: every EXTINF <= the target

  MediaPlaylistWriter bad(video_config());
  CHECK(!bad.add_segment("", 360000));
  CHECK(!bad.add_segment("seg 1.m4s", 360000));         // a space
  CHECK(!bad.add_segment("seg\n#EXT-X-ENDLIST", 360000));  // must not be able to add a line
  CHECK(!bad.add_segment("#seg.m4s", 360000));          // would read as a comment
  CHECK(!bad.add_segment("seg.m4s", 0));
  CHECK_EQ(bad.segments(), size_t(0));
}

TEST(hls_multivariant_playlist_names_each_track_once) {
  VariantStream v;
  v.uri = "video/index.m3u8";
  v.bandwidth = 4000000;
  v.codecs = "avc1.42C028";
  v.width = 1920;
  v.height = 1080;
  v.frame_rate_milli = 30000;
  std::string text, error;
  CHECK(write_multivariant_playlist({v}, text, &error));
  CHECK_EQ(text,
           "#EXTM3U\n"
           "#EXT-X-VERSION:7\n"
           "#EXT-X-INDEPENDENT-SEGMENTS\n"
           "#EXT-X-STREAM-INF:BANDWIDTH=4000000,CODECS=\"avc1.42C028\",RESOLUTION=1920x1080,FRAME-RATE=30.000\n"
           "video/index.m3u8\n");

  // The server counts lines containing EXT-X-MEDIA or EXT-X-STREAM-INF: that many tracks will come.
  size_t tracks = 0;
  for (size_t at = 0; (at = text.find("EXT-X-STREAM-INF", at)) != std::string::npos; at++) tracks++;
  CHECK_EQ(tracks, size_t(1));
  CHECK(text.find("EXT-X-MEDIA:") == std::string::npos);

  CHECK(is_master(text));
  auto p = parse_master(text, &error);
  CHECK_EQ(error, "");
  if (!p) return;
  CHECK_EQ(p->variants.size(), size_t(1));
  if (p->variants.size() != 1) return;
  CHECK_EQ(p->variants[0].uri, "video/index.m3u8");
  CHECK_EQ(p->variants[0].bandwidth, 4000000u);
  CHECK_EQ(p->variants[0].codecs, "avc1.42C028");
  CHECK_EQ(p->variants[0].width, 1920u);
  CHECK(p->variants[0].frame_rate == 30.0);

  VariantStream plain = v;  // size and frame rate are optional
  plain.width = 0;
  plain.frame_rate_milli = 0;
  CHECK(write_multivariant_playlist({plain}, text));
  CHECK(text.find("#EXT-X-STREAM-INF:BANDWIDTH=4000000,CODECS=\"avc1.42C028\"\n") != std::string::npos);

  VariantStream bad = v;
  bad.bandwidth = 0;
  CHECK(!write_multivariant_playlist({bad}, text, &error));
  CHECK(error.find("BANDWIDTH") != std::string::npos);
  bad = v;
  bad.codecs = "avc1.42C028\"";  // a quote would end the attribute early
  CHECK(!write_multivariant_playlist({bad}, text));
  CHECK(!write_multivariant_playlist({}, text));
}

// The segmenter feeding the playlist writer: what the recorder does for every segment.
namespace {
struct PlaylistSink : mp4::SegmentSink {
  MediaPlaylistWriter playlist{video_config()};
  std::vector<std::string> headers;  // the X-EXTINF-duration of each upload
  std::vector<uint64_t> starts;
  void on_segment_start(uint64_t, uint64_t start) override { starts.push_back(start); }
  void on_bytes(const uint8_t*, size_t) override {}
  void on_segment_end(const mp4::SegmentInfo& info) override {
    playlist.add_segment("segment_" + std::to_string(info.number) + ".m4s", info.duration);
    headers.push_back(format_duration(info.duration, 90000));
  }
};
}  // namespace

TEST(hls_playlist_follows_the_segmenter) {
  PlaylistSink sink;
  mp4::SegmenterConfig c;  // 4 s segments, 90000 ticks/s
  c.first_segment = 1001;
  mp4::Segmenter s(c, sink);
  // 30.03 fps (2997 ticks a frame), a keyframe every 30 frames, 10 s of video.
  uint64_t time = 0;
  for (uint32_t i = 0; i < 300; i++, time += 2997) {
    Bytes sample = {0, 0, 0, 1, uint8_t(i % 30 == 0 ? 0x65 : 0x41)};
    CHECK(s.push(sample.data(), sample.size(), time, i % 30 == 0));
  }
  CHECK(s.finish(time));

  CHECK_EQ(sink.headers.size(), size_t(3));
  if (sink.headers.size() != 3) return;
  CHECK_EQ(sink.headers[0], "3.99600");  // what goes into X-EXTINF-duration ...
  CHECK_EQ(sink.headers[2], "1.99800");
  auto p = parse_media(sink.playlist.final());
  CHECK(p && p->ended && p->segments.size() == 3);
  if (!p || p->segments.size() != 3) return;
  CHECK_EQ(p->segments[0].uri, "segment_1001.m4s");
  CHECK(p->segments[0].duration == 3.996);  // ... is what the playlist's EXTINF says
  // No timestamps in a playlist: a segment's place is the sum before it. It must match the
  // segment's own start (its tfdt), or the player would put it somewhere else.
  for (size_t i = 0; i < 3; i++) {
    double tfdt = double(sink.starts[i]) / 90000;
    CHECK(p->segments[i].start > tfdt - 0.00002 && p->segments[i].start < tfdt + 0.00002);
  }
  CHECK(!sink.playlist.target_exceeded());
}

TEST(hls_playlist_type_is_a_setting) {
  auto lines_with = [](const std::string& text, const std::string& what) {
    size_t n = 0;
    for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at++) n++;
    return n;
  };
  MediaPlaylistConfig c;
  c.init_uri = "v.init";
  CHECK_EQ(c.media_sequence, uint64_t(0));  // RFC 8216's default
  CHECK(c.type == PlaylistType::event && c.final_type == PlaylistType::event);

  // No type at all: a playlist that may change in any way, such as a sliding live window.
  c.type = c.final_type = PlaylistType::none;
  MediaPlaylistWriter none(c);
  none.add_segment("s0.m4s", 360000);
  CHECK_EQ(lines_with(none.initial() + none.growing() + none.final(), "PLAYLIST-TYPE"), size_t(0));
  CHECK(none.initial().find("#EXT-X-MEDIA-SEQUENCE:0\n") != std::string::npos);
  auto p = parse_media(none.final());
  CHECK(p && p->type.empty() && p->ended);

  // No type while growing, VOD once complete: what Matter's reference server checks for
  // (validation.py, after the spec revision of 2025-12; the spec changed to EVENT in 2026-02).
  c.type = PlaylistType::none;
  c.final_type = PlaylistType::vod;
  MediaPlaylistWriter vod(c);
  vod.add_segment("s0.m4s", 360000);
  CHECK_EQ(lines_with(vod.initial(), "PLAYLIST-TYPE"), size_t(0));
  CHECK_EQ(lines_with(vod.growing(), "PLAYLIST-TYPE"), size_t(0));
  CHECK(vod.final().find("#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-INDEPENDENT-SEGMENTS\n") != std::string::npos);
  p = parse_media(vod.final());
  CHECK(p && p->type == "VOD" && p->ended);
}
