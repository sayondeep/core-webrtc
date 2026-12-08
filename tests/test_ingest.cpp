// Step C1.15b — DASH-IF Live Media Ingest: what is uploaded, in which order,
// under which name (src/ingest/ingest.h). Every test records the uploads a
// session hands out and compares them with the rule they follow.

#include <cstdio>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "ingest/ingest.h"
#include "mp4/box.h"
#include "mp4/cmaf.h"
#include "mp4/filler.h"
#include "h264/nal.h"
#include "h264/pcm_encoder.h"
#include "h264/pps.h"
#include "test.h"

using namespace wr;
using namespace wr::ingest;

namespace {

// Keeps every upload, in order. `fail_at`: refuse that upload (1 = the first).
struct Recorder : UploadSink {
  std::vector<Upload> list;
  size_t fail_at = 0, calls = 0;
  bool upload(Upload&& u, std::string* error) override {
    if (++calls == fail_at) {
      *error = "503 from the receiver";
      return false;
    }
    list.push_back(std::move(u));
    return true;
  }
  std::vector<std::string> paths() const {
    std::vector<std::string> out;
    for (const Upload& u : list) out.push_back(u.path);
    return out;
  }
  std::string text(size_t i) const { return std::string(list[i].body.begin(), list[i].body.end()); }
};

// A Baseline SPS (1280x720) and PPS, as in the writer tests.
TrackConfig track(const std::string& id, uint32_t mp4_track_id = 1) {
  TrackConfig t;
  t.id = id;
  t.video.track_id = mp4_track_id;
  t.video.sps = from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724");
  t.video.pps = from_hex("68ce3c80");
  t.bandwidth = 2000000;
  t.frame_rate_milli = 30000;
  return t;
}

const int64_t kNow = 1765000000000;  // a wall-clock time, ms since 1970

// A 30 fps camera for `frames` frames with a keyframe every `gop` frames, on
// every track in step (frame i of track 0, then of track 1, ...). Frames are
// placeholders — the session never looks inside.
bool record(IngestSession& s, size_t tracks, std::string* error, uint64_t frames = 90, uint64_t gop = 30) {
  const uint64_t tick = 3000;  // 90000 / 30
  if (!s.start(0, kNow, error)) return false;
  Bytes frame = from_hex("00000002 6588");
  for (uint64_t i = 0; i < frames; i++)
    for (size_t t = 0; t < tracks; t++)
      if (!s.push(t, frame.data(), frame.size(), i * tick, i % gop == 0, kNow + int64_t(i) * 33, error)) return false;
  return s.finish(frames * tick, kNow + int64_t(frames) * 33, error);
}

IngestConfig config(Interface i) {
  IngestConfig c;
  c.interface = i;
  c.segments.segment_ms = 1000;
  return c;
}

size_t count(const std::string& text, const std::string& what) {
  size_t n = 0;
  for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) n++;
  return n;
}

}  // namespace

TEST(ingest_names_relative_paths_and_types) {
  CHECK_EQ(expand("$RepresentationID$/segment-$Number$.cmfv", "video", 7), "video/segment-7.cmfv");
  CHECK_EQ(expand("$Time$.m4s", "x", 1), "$Time$.m4s");  // unknown: left alone (validate() refuses it)
  // C1.25c: only the id; $Number$ stays for the player.
  CHECK_EQ(expand_id("$RepresentationID$/segment_$Number$.m4s", "video"), "video/segment_$Number$.m4s");
  CHECK_EQ(expand_id("$RepresentationID$/$RepresentationID$.init", "cam"), "cam/cam.init");
  CHECK_EQ(expand_id("$RepresentationID$.m4s", "$RepresentationID$"), "$RepresentationID$.m4s");  // no endless loop
  CHECK_EQ(expand_id("init.mp4", "video"), "init.mp4");

  CHECK_EQ(relative_path("video.m3u8", "video/init.cmfv"), "video/init.cmfv");
  CHECK_EQ(relative_path("session_1/video/index.m3u8", "session_1/video/segment_1001.m4s"), "segment_1001.m4s");
  CHECK_EQ(relative_path("session_1/index.m3u8", "session_1/video/index.m3u8"), "video/index.m3u8");
  CHECK_EQ(relative_path("a/x.m3u8", "b/y.m4s"), "../b/y.m4s");
  CHECK_EQ(relative_path("manifest.mpd", "$RepresentationID$/init.cmfv"), "$RepresentationID$/init.cmfv");

  // DASH-IF Table 6.
  CHECK_EQ(content_type_for("video/segment-1.cmfv"), "video/mp4");
  CHECK_EQ(content_type_for("video/segment_1001.m4s"), "video/iso.segment");
  CHECK_EQ(content_type_for("video/video.init"), "video/mp4");
  CHECK_EQ(content_type_for("a/audio.cmfa"), "audio/mp4");
  CHECK_EQ(content_type_for("manifest.mpd"), "application/dash+xml");
  CHECK_EQ(content_type_for("x/index.M3U8"), "application/vnd.apple.mpegurl");
  CHECK_EQ(content_type_for("clip.bin"), "");
  CHECK_EQ(content_type_for("folder.v2/file"), "");  // a dot in a folder is not an extension
}

TEST(ingest_refuses_names_a_receiver_should_not_get) {
  std::string error;
  CHECK(IngestSession::validate(config(Interface::hls), &error));
  auto refused = [&](void (*change)(IngestConfig&), const char* expected) {
    IngestConfig c = config(Interface::hls);
    change(c);
    bool ok = IngestSession::validate(c, &error);
    CHECK(!ok);
    if (error.find(expected) == std::string::npos) std::printf("      got: %s\n", error.c_str());
    CHECK(error.find(expected) != std::string::npos);
  };
  refused([](IngestConfig& c) { c.naming.init = "init.cmfv"; }, "needs $RepresentationID$");
  refused([](IngestConfig& c) { c.naming.media = "$RepresentationID$/segment.cmfv"; }, "needs $Number$, once");
  refused([](IngestConfig& c) { c.naming.media = "$RepresentationID$/$Number$-$Number$.cmfv"; }, "needs $Number$, once");
  refused([](IngestConfig& c) { c.naming.init = "$RepresentationID$/$Number$.cmfv"; }, "no $Number$");
  refused([](IngestConfig& c) { c.naming.multivariant = "$RepresentationID$.m3u8"; }, "no $RepresentationID$");
  refused([](IngestConfig& c) { c.naming.media = "$RepresentationID$/$Time$.cmfv"; }, "$Time$ is not supported");
  refused([](IngestConfig& c) { c.naming.media = "$RepresentationID$/s$$-$Number$.cmfv"; }, "$$ is not supported");
  refused([](IngestConfig& c) { c.naming.media = "$RepresentationID$/seg-$Number.cmfv"; }, "without its pair");
  refused([](IngestConfig& c) { c.naming.media = "../$RepresentationID$/$Number$.cmfv"; }, "'..'");
  refused([](IngestConfig& c) { c.naming.media = "/$RepresentationID$/$Number$.cmfv"; }, "leading");
  refused([](IngestConfig& c) { c.naming.media = "$RepresentationID$/$Number$.cmfv?x=1"; }, "only letters");
  refused([](IngestConfig& c) { c.naming.media = "$RepresentationID$/$Number$.bin"; }, "Table 6");
  refused([](IngestConfig& c) { c.naming.prefix = "session_1"; }, "must end with '/'");
  refused([](IngestConfig& c) { c.naming.media_playlist = "$RepresentationID$.mpd"; }, ".m3u8");
  refused([](IngestConfig& c) { c.segments.segment_ms = 100; }, "");  // the segmenter's own limits

  Recorder r;
  IngestSession s(config(Interface::cmaf), r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(!s.add_track(track("video", 2), &error));
  CHECK(error.find("used twice") != std::string::npos);
  CHECK(!s.add_track(track("vid eo", 2), &error));
  CHECK(!s.add_track(track("other", 1), &error));  // the same MP4 track id
  TrackConfig broken = track("broken", 3);
  broken.video.sps = from_hex("6742c0");
  CHECK(!s.add_track(broken, &error));
  TrackConfig slow = track("slow", 4);
  slow.keyframe_interval_ms = 3000;  // segments of 1000 ms cannot end at keyframes 3 s apart
  CHECK(!s.add_track(slow, &error));
  CHECK(error.find("not a multiple of the keyframe interval 3000 ms") != std::string::npos);
  CHECK(r.list.empty());  // nothing goes out before start()
}

// Names are checked with the real track ids: no two files of a session may share a name.
TEST(ingest_refuses_track_ids_whose_files_would_collide) {
  std::string error;
  auto start_fails = [&](Interface i, std::vector<std::string> ids, void (*change)(IngestConfig&)) {
    Recorder r;
    IngestConfig c = config(i);
    if (change) change(c);
    IngestSession s(c, r);
    uint32_t mp4_id = 1;
    for (const std::string& id : ids) CHECK(s.add_track(track(id, mp4_id++), &error));
    bool ok = s.start(0, kNow, &error);
    CHECK(r.list.empty());
    return !ok;
  };
  // "master" would turn its media playlist into master.m3u8, over the multivariant playlist.
  CHECK(start_fails(Interface::hls, {"master"}, nullptr));
  CHECK(error.find("would both be \"master.m3u8\"") != std::string::npos);
  // A CMAF header that looks like a segment: "a/1.cmfv" is also segment 1.
  CHECK(start_fails(Interface::cmaf, {"a"}, [](IngestConfig& c) {
    c.cmaf_mpd = false;
    c.naming.init = "$RepresentationID$/1.cmfv";
    c.naming.media = "$RepresentationID$/$Number$.cmfv";
  }));
  CHECK(error.find("looks like a segment of \"a\"") != std::string::npos);
  // Segment names that can meet: "v" + "12" + ".cmfv" and "v1" + "2" + ".cmfv".
  CHECK(start_fails(Interface::cmaf, {"v", "v1"}, [](IngestConfig& c) {
    c.cmaf_mpd = false;
    c.naming.media = "$RepresentationID$$Number$.cmfv";
  }));
  CHECK(error.find("can get the same name") != std::string::npos);
  // The segment settings against the track's real clock, not the default 90 kHz.
  Recorder r;
  IngestConfig c = config(Interface::cmaf);
  c.segments.chunk_ms = 500;
  IngestSession s(c, r);
  TrackConfig coarse = track("video");
  coarse.video.timescale = 1;  // one tick per second: a 0.5 s chunk would be 0 ticks
  CHECK(s.add_track(coarse, &error));
  CHECK(!s.start(0, kNow, &error));
  CHECK(error.find("too coarse") != std::string::npos);
  CHECK(r.list.empty());  // refused before anything went out
}

// C1.25c: the MPD with the track's id written into its templates; the files keep
// their names. An id that would read as a variable cannot get in at all.
TEST(ingest_mpd_names_expanded_changes_the_mpd_not_the_files) {
  Recorder r;
  std::string error;
  IngestConfig c = config(Interface::dash);
  c.mpd_names_expanded = true;
  IngestSession s(c, r);
  CHECK(s.add_track(track("cam"), &error));
  CHECK(record(s, 1, &error));
  CHECK_EQ(error, "");
  bool init_sent = false;
  for (const auto& p : r.paths()) init_sent = init_sent || p == "cam/init.cmfv";
  CHECK(init_sent);
  if (r.list.empty()) return;
  const std::string last = r.text(r.list.size() - 1);
  CHECK(last.find("initialization=\"cam/init.cmfv\"") != std::string::npos);
  CHECK(last.find("media=\"cam/segment-$Number$.cmfv\"") != std::string::npos);
  CHECK(last.find("$RepresentationID$") == std::string::npos);

  Recorder r2;
  IngestSession s2(c, r2);
  CHECK(!s2.add_track(track("a$Number$"), &error));
  CHECK(error.find("letters, digits") != std::string::npos);
}

// DASH-IF §6.2: Interface-1 — the MPD first (it names the tracks), then the
// CMAF header, then one CMAF segment per request.
TEST(ingest_interface_1_sends_mpd_header_then_segments) {
  Recorder r;
  std::string error;
  IngestSession s(config(Interface::cmaf), r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(record(s, 1, &error));
  CHECK_EQ(error, "");
  const std::vector<std::string> expected = {"manifest.mpd", "video/init.cmfv", "video/segment-1.cmfv",
                                             "video/segment-2.cmfv", "video/segment-3.cmfv"};
  CHECK(r.paths() == expected);
  CHECK_EQ(s.uploads(), uint64_t(5));
  CHECK(s.problems().empty());
  if (r.list.size() != 5) return;
  // The MPD names the files by template, with $RepresentationID$ as DASH-IF asks.
  CHECK(r.text(0).find("type=\"dynamic\"") != std::string::npos);
  CHECK(r.text(0).find("initialization=\"$RepresentationID$/init.cmfv\"") != std::string::npos);
  CHECK(r.text(0).find("media=\"$RepresentationID$/segment-$Number$.cmfv\"") != std::string::npos);
  CHECK(r.text(0).find("<Representation id=\"video\"") != std::string::npos);
  CHECK_EQ(r.list[0].content_type, "application/dash+xml");
  CHECK_EQ(r.list[1].content_type, "video/mp4");
  CHECK(r.list[2].method == Method::put);
  CHECK(r.list[2].headers.empty());

  // What was uploaded is one CMAF track: header + segments in order.
  Bytes track_bytes;
  for (size_t i = 1; i < r.list.size(); i++) track_bytes.insert(track_bytes.end(), r.list[i].body.begin(), r.list[i].body.end());
  auto report = mp4::check_cmaf(track_bytes.data(), track_bytes.size(), &error);
  CHECK(report && report->failures() == 0);

  // Without the MPD; and POST instead of PUT.
  Recorder r2;
  IngestConfig c = config(Interface::cmaf);
  c.cmaf_mpd = false;
  c.method = Method::post;
  IngestSession s2(c, r2);
  CHECK(s2.add_track(track("video"), &error));
  CHECK(record(s2, 1, &error));
  CHECK_EQ(r2.list.size(), size_t(4));
  if (!r2.list.empty()) CHECK_EQ(r2.list[0].path, "video/init.cmfv");
  for (const Upload& u : r2.list) CHECK(u.method == Method::post);
}

// Several tracks: every header first, then the segments as they complete —
// with tracks recorded side by side, segment n of each track in turn.
TEST(ingest_interface_1_two_tracks_take_turns) {
  Recorder r;
  std::string error;
  IngestConfig c = config(Interface::cmaf);
  c.cmaf_mpd = false;
  IngestSession s(c, r);
  CHECK(s.add_track(track("video1", 1), &error));
  CHECK(s.add_track(track("video2", 2), &error));
  CHECK(record(s, 2, &error));
  const std::vector<std::string> expected = {
      "video1/init.cmfv",      "video2/init.cmfv",      "video1/segment-1.cmfv", "video2/segment-1.cmfv",
      "video1/segment-2.cmfv", "video2/segment-2.cmfv", "video1/segment-3.cmfv", "video2/segment-3.cmfv"};
  CHECK(r.paths() == expected);

  // An MPD for two tracks is not written yet.
  Recorder r2;
  IngestSession s2(config(Interface::cmaf), r2);
  CHECK(s2.add_track(track("video1", 1), &error));
  CHECK(s2.add_track(track("video2", 2), &error));
  CHECK(!s2.start(0, kNow, &error));
  CHECK(error.find("several tracks") != std::string::npos);
}

// DASH-IF §7.3.4: HLS — "segment, then playlist", after every segment. Taken
// one step further: a file goes out only after every file it names, so the
// multivariant playlist follows the first media playlist, and the init
// segment comes before any playlist naming it. The last playlist ends with ENDLIST.
TEST(ingest_hls_uploads_a_file_only_after_what_it_names) {
  Recorder r;
  std::string error;
  IngestSession s(config(Interface::hls), r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(record(s, 1, &error));
  CHECK_EQ(error, "");
  const std::vector<std::string> expected = {"video/init.cmfv",      "video/segment-1.cmfv", "video.m3u8",
                                             "master.m3u8",          "video/segment-2.cmfv", "video.m3u8",
                                             "video/segment-3.cmfv", "video.m3u8"};
  CHECK(r.paths() == expected);
  if (r.list.size() != 8) return;
  // The multivariant playlist points at the media playlist, relative to itself.
  CHECK(r.text(3).find("#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.42C01E\",RESOLUTION=1280x720") != std::string::npos);
  CHECK(r.text(3).find("\nvideo.m3u8\n") != std::string::npos);
  // The media playlist grows by one segment per upload; its paths are relative to it.
  CHECK_EQ(count(r.text(2), "#EXTINF:"), size_t(1));
  CHECK_EQ(count(r.text(5), "#EXTINF:"), size_t(2));
  CHECK_EQ(count(r.text(7), "#EXTINF:"), size_t(3));
  CHECK(r.text(2).find("#EXT-X-MAP:URI=\"video/init.cmfv\"") != std::string::npos);
  CHECK(r.text(2).find("#EXTINF:1.00000,\nvideo/segment-1.cmfv\n") != std::string::npos);
  CHECK(r.text(2).find("#EXT-X-MEDIA-SEQUENCE:1") != std::string::npos);
  CHECK(r.text(5).find("#EXT-X-ENDLIST") == std::string::npos);
  CHECK(r.text(7).size() >= 15 && r.text(7).substr(r.text(7).size() - 15) == "#EXT-X-ENDLIST\n");
  CHECK_EQ(r.list[2].content_type, "application/vnd.apple.mpegurl");

  // Two tracks: the multivariant playlist waits for both media playlists.
  Recorder r2;
  IngestSession s2(config(Interface::hls), r2);
  CHECK(s2.add_track(track("a", 1), &error));
  CHECK(s2.add_track(track("b", 2), &error));
  CHECK(record(s2, 2, &error));
  const std::vector<std::string> two = {"a/init.cmfv", "b/init.cmfv", "a/segment-1.cmfv", "a.m3u8", "b/segment-1.cmfv",
                                        "b.m3u8",      "master.m3u8", "a/segment-2.cmfv", "a.m3u8", "b/segment-2.cmfv",
                                        "b.m3u8",      "a/segment-3.cmfv", "a.m3u8",      "b/segment-3.cmfv", "b.m3u8"};
  CHECK(r2.paths() == two);
}

// A protocol on top of the standard changes settings, not code. This is the
// shape Matter's Push AV asks for (C1.15e): a session folder, its own names,
// numbers from 1001, the playlists only at the start and the end, and a header
// with each segment's duration so the receiver can build the playlist itself.
TEST(ingest_hls_start_and_end_with_names_and_a_header_of_its_own) {
  Recorder r;
  std::string error;
  IngestConfig c = config(Interface::hls);
  c.naming.prefix = "session_1/";
  c.naming.init = "$RepresentationID$/$RepresentationID$.init";
  c.naming.media = "$RepresentationID$/segment_$Number$.m4s";
  c.naming.multivariant = "index.m3u8";
  c.naming.media_playlist = "$RepresentationID$/index.m3u8";
  c.segments.first_segment = 1001;
  c.manifest_updates = ManifestUpdates::start_and_end;
  std::vector<std::string> seen;
  c.on_segment = [&seen](const SegmentUpload& s, Upload& u) {
    seen.push_back(s.track);
    u.headers.push_back({"X-Duration", hls::format_duration(s.segment.duration, s.timescale)});
  };
  IngestSession s(c, r);
  CHECK(s.add_track(track("video1", 1), &error));
  CHECK(s.add_track(track("video2", 2), &error));
  CHECK(record(s, 2, &error));
  CHECK_EQ(error, "");
  const std::vector<std::string> expected = {
      "session_1/index.m3u8",
      "session_1/video1/index.m3u8",       "session_1/video2/index.m3u8",
      "session_1/video1/video1.init",      "session_1/video2/video2.init",
      "session_1/video1/segment_1001.m4s", "session_1/video2/segment_1001.m4s",
      "session_1/video1/segment_1002.m4s", "session_1/video2/segment_1002.m4s",
      "session_1/video1/segment_1003.m4s", "session_1/video2/segment_1003.m4s",
      "session_1/video1/index.m3u8",       "session_1/video2/index.m3u8"};
  CHECK(r.paths() == expected);
  const std::vector<std::string> tracks_seen = {"video1", "video2", "video1", "video2", "video1", "video2"};
  CHECK(seen == tracks_seen);
  if (r.list.size() != expected.size()) return;
  CHECK_EQ(count(r.text(0), "#EXT-X-STREAM-INF"), size_t(2));  // a receiver counts the tracks here
  CHECK(r.text(0).find("\nvideo1/index.m3u8\n") != std::string::npos);
  CHECK_EQ(count(r.text(1), "#EXTINF"), size_t(0));  // empty: the tracks start
  CHECK(r.text(1).find("#EXT-X-PLAYLIST-TYPE:EVENT") != std::string::npos);
  CHECK(r.text(1).find("#EXT-X-MAP:URI=\"video1.init\"") != std::string::npos);
  CHECK(r.text(1).find("#EXT-X-MEDIA-SEQUENCE:1001") != std::string::npos);
  CHECK_EQ(count(r.text(11), "#EXTINF"), size_t(3));  // complete: the tracks end
  CHECK(r.text(11).find("\nsegment_1001.m4s\n") != std::string::npos);
  CHECK(r.text(12).find("#EXT-X-ENDLIST") != std::string::npos);
  // The header on every segment, and only there.
  for (size_t i = 0; i < r.list.size(); i++) {
    bool segment = r.list[i].path.find("segment_") != std::string::npos;
    CHECK_EQ(r.list[i].headers.size(), size_t(segment ? 1 : 0));
    if (segment && !r.list[i].headers.empty()) {
      CHECK_EQ(r.list[i].headers[0].first, "X-Duration");
      CHECK_EQ(r.list[i].headers[0].second, "1.00000");
    }
  }
  CHECK_EQ(r.list[5].content_type, "video/iso.segment");
}

// DASH, every segment: the live MPD after each segment with a timeline of the
// segments so far, a static one with every segment at the end.
TEST(ingest_dash_updates_the_live_mpd_after_every_segment) {
  Recorder r;
  std::string error;
  IngestSession s(config(Interface::dash), r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(record(s, 1, &error));
  CHECK_EQ(error, "");
  const std::vector<std::string> expected = {"video/init.cmfv", "video/segment-1.cmfv", "manifest.mpd", "video/segment-2.cmfv",
                                             "manifest.mpd",    "video/segment-3.cmfv", "manifest.mpd"};
  CHECK(r.paths() == expected);
  if (r.list.size() != expected.size()) return;
  CHECK(r.text(2).find("type=\"dynamic\"") != std::string::npos);
  CHECK(r.text(2).find("<S t=\"0\" d=\"90000\"/>") != std::string::npos);  // one segment so far
  CHECK(r.text(4).find("<S t=\"0\" d=\"90000\" r=\"1\"/>") != std::string::npos);
  CHECK(r.text(2).find("<UTCTiming schemeIdUri=\"urn:mpeg:dash:utc:http-head:2014\" value=\"manifest.mpd\"") !=
        std::string::npos);
  CHECK(r.text(6).find("type=\"static\"") != std::string::npos);
  CHECK(r.text(6).find("<S t=\"0\" d=\"90000\" r=\"2\"/>") != std::string::npos);  // three segments of 1 s
}

// C1.25c: the last MPD as FFmpeg writes it — one nominal duration, mimeType on the
// Representation — when the segments allow it; else it keeps its timeline.
TEST(ingest_dash_final_mpd_nominal_when_the_segments_allow_it) {
  Recorder r;
  std::string error;
  IngestConfig c = config(Interface::dash);
  c.mpd_final_nominal = true;
  c.mpd_mime_on_representation = true;
  IngestSession s(c, r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(record(s, 1, &error));  // three segments of exactly 1 s
  CHECK_EQ(error, "");
  if (r.list.empty()) return;
  const std::string last = r.text(r.list.size() - 1);
  CHECK(last.find("type=\"static\"") != std::string::npos);
  CHECK(last.find("duration=\"90000\"") != std::string::npos);
  CHECK(last.find("<SegmentTimeline>") == std::string::npos);
  CHECK(last.find("mediaPresentationDuration=\"PT3.000S\"") != std::string::npos);
  CHECK(last.find("<Representation id=\"video\" mimeType=\"video/mp4\"") != std::string::npos);

  // A keyframe every 1.667 s under 1 s segments: the second starts 0.667 s from its place.
  Recorder r2;
  IngestSession s2(c, r2);
  CHECK(s2.add_track(track("video"), &error));
  CHECK(record(s2, 1, &error, 150, 50));
  CHECK_EQ(error, "");
  if (r2.list.empty()) return;
  const std::string last2 = r2.text(r2.list.size() - 1);
  CHECK(last2.find("type=\"static\"") != std::string::npos);
  CHECK(last2.find("<SegmentTimeline>") != std::string::npos);
  CHECK(last2.find("<S t=\"0\" d=\"150000\" r=\"2\"/>") != std::string::npos);

  // A keyframe every 1.1 s: the second segment starts 0.1 s (three frames) late — DASH would still
  // allow it, a seeking player would skip 0.1 s: the timeline.
  Recorder r3;
  IngestSession s3(c, r3);
  CHECK(s3.add_track(track("video"), &error));
  CHECK(record(s3, 1, &error, 90, 33));
  CHECK_EQ(error, "");
  if (r3.list.empty()) return;
  const std::string last3 = r3.text(r3.list.size() - 1);
  CHECK(last3.find("<SegmentTimeline>") != std::string::npos);
  CHECK(s3.problems().size() == 1 && s3.problems()[0].find("the last MPD has a timeline") != std::string::npos);
  CHECK(s.problems().empty());  // the exact one: nominal, nothing to report
}

// DASH, start and end: a live MPD with one nominal duration first (players
// compute from the clock which segment exists), the static one last.
TEST(ingest_dash_start_and_end_sends_a_nominal_live_mpd_first) {
  Recorder r;
  std::string error;
  IngestConfig c = config(Interface::dash);
  c.manifest_updates = ManifestUpdates::start_and_end;
  IngestSession s(c, r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(record(s, 1, &error));
  const std::vector<std::string> expected = {"manifest.mpd",         "video/init.cmfv",      "video/segment-1.cmfv",
                                             "video/segment-2.cmfv", "video/segment-3.cmfv", "manifest.mpd"};
  CHECK(r.paths() == expected);
  if (r.list.size() != expected.size()) return;
  CHECK(r.text(0).find("type=\"dynamic\"") != std::string::npos);
  CHECK(r.text(0).find("duration=\"90000\"") != std::string::npos);  // one nominal segment duration
  CHECK(r.text(5).find("type=\"static\"") != std::string::npos);
  CHECK(s.problems().empty());
}

// A keyframe interval longer than SegmentDuration (or keyframes that come
// late) makes longer segments than the manifests already sent promised. The
// session cannot take back what it uploaded; it says so in problems().
TEST(ingest_reports_manifests_the_segments_no_longer_match) {
  std::string error;
  // DASH, nominal live MPD: keyframes every 2 s, segments of 1 s.
  Recorder r;
  IngestConfig c = config(Interface::dash);
  c.manifest_updates = ManifestUpdates::start_and_end;
  IngestSession s(c, r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(record(s, 1, &error, 120, 60));
  CHECK_EQ(s.problems().size(), size_t(1));
  if (!s.problems().empty()) CHECK(s.problems()[0].find("no longer matches the segments") != std::string::npos);
  // Every segment: the live MPD always describes the real segments — nothing to report.
  Recorder r2;
  IngestSession s2(config(Interface::dash), r2);
  CHECK(s2.add_track(track("video"), &error));
  CHECK(record(s2, 1, &error, 120, 60));
  CHECK(s2.problems().empty());
  // HLS: a 2 s segment after a playlist said "target 1 s".
  for (ManifestUpdates m : {ManifestUpdates::every_segment, ManifestUpdates::start_and_end}) {
    Recorder r3;
    IngestConfig h = config(Interface::hls);
    h.manifest_updates = m;
    IngestSession s3(h, r3);
    CHECK(s3.add_track(track("video"), &error));
    CHECK(record(s3, 1, &error, 120, 60));
    CHECK_EQ(s3.problems().size(), size_t(1));
    if (!s3.problems().empty()) CHECK(s3.problems()[0].find("RFC 8216") != std::string::npos);
  }
}

// A refused upload stops the session: the error comes back from the call that
// caused it, and every later call fails with it.
TEST(ingest_stops_at_a_failed_upload) {
  std::string error;
  Recorder r;
  r.fail_at = 3;  // init, segment 1, then its playlist fails
  IngestSession s(config(Interface::hls), r);
  CHECK(s.add_track(track("video"), &error));
  CHECK(s.start(0, kNow, &error));
  Bytes frame = from_hex("00000002 6588");
  bool ok = true;
  uint64_t i = 0;
  for (; ok && i < 90; i++) ok = s.push(0, frame.data(), frame.size(), i * 3000, i % 30 == 0, kNow, &error);
  CHECK(!ok);
  CHECK_EQ(i, uint64_t(31));  // the frame that completed segment 1
  CHECK(error.find("503 from the receiver") != std::string::npos);
  CHECK_EQ(s.uploads(), uint64_t(2));  // only what the sink accepted
  CHECK(!s.push(0, frame.data(), frame.size(), 93000, false, kNow, &error));
  CHECK(error.find("failed earlier") != std::string::npos);
  CHECK(!s.finish(270000, kNow, &error));

  // Wrong order is only an error, not a failure.
  Recorder r2;
  IngestSession s2(config(Interface::dash), r2);
  CHECK(s2.add_track(track("video"), &error));
  CHECK(!s2.push(0, frame.data(), frame.size(), 0, true, kNow, &error));  // before start()
  CHECK(!s2.start(0, 0, &error));                                          // no wall-clock time
  CHECK(s2.start(0, kNow, &error));
  TrackConfig no_rate = track("video");
  no_rate.bandwidth = 0;
  Recorder r3;
  IngestSession s3(config(Interface::hls), r3);
  CHECK(s3.add_track(no_rate, &error));
  CHECK(!s3.start(0, kNow, &error));
  CHECK(error.find("bandwidth") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Step C1.15c — what the segments carry for the receiver.
// ---------------------------------------------------------------------------

namespace {

std::string top_boxes(const Bytes& bytes) {
  std::string out;
  mp4::walk(bytes.data(), bytes.size(), [&](const mp4::Box& b) {
    if (b.depth == 0) out += mp4::fourcc_text(b.type) + " ";
  });
  return out;
}

// The payload of the first box of a type anywhere in `bytes` (after version and flags), as hex.
std::string payload_hex(const Bytes& bytes, const char (&type)[5]) {
  std::string out;
  mp4::walk(bytes.data(), bytes.size(), [&](const mp4::Box& b) {
    if (out.empty() && b.type == mp4::fourcc(type)) out = to_hex(b.payload, b.payload_size);
  });
  return out;
}

}  // namespace

TEST(ingest_segments_carry_what_dash_if_asks_for) {
  // 1 s segments of two 500 ms chunks, 3 s of video.
  Recorder r;
  IngestConfig c = config(Interface::cmaf);
  c.cmaf_mpd = false;
  c.segments.chunk_ms = 500;
  IngestSession s(c, r);
  TrackConfig t = track("video");
  t.average_bitrate = 1500000;
  std::string error;
  CHECK(s.add_track(t, &error) && record(s, 1, &error));
  CHECK_EQ(error, "");
  CHECK_EQ(r.list.size(), size_t(4));  // header + 3 segments
  if (r.list.size() != 4) return;

  // The header: btrt with the bandwidth as maximum and the encoder's average.
  CHECK_EQ(payload_hex(r.list[0].body, "btrt"), "00000000" "001e8480" "0016e360");

  for (size_t i = 1; i < 4; i++) {
    const Bytes& seg = r.list[i].body;
    // A prft before every moof; the second chunk marked as a chunk.
    CHECK_EQ(top_boxes(seg), "styp prft moof mdat styp prft moof mdat ");
    // Only the last segment says "no more segments".
    std::string brands = payload_hex(seg, "styp");
    CHECK_EQ(brands.find("6c6d7367") != std::string::npos, i == 3);  // "lmsg"
  }
  // Segment 2 starts at media time 1 s: captured 1 s after the first frame (kNow, a whole second).
  // prft payload (after version 1 and flags 24): track 1, NTP time, media time.
  CHECK_EQ(payload_hex(r.list[2].body, "prft"), "00000001" "ecde41c1" "00000000" "0000000000015f90");

  // The same without what C1.15c added: as C1.15b uploaded it.
  Recorder plain_r;
  c.producer_times = c.mark_chunks = c.mark_last = false;
  IngestSession plain(c, plain_r);
  CHECK(plain.add_track(t, &error) && record(plain, 1, &error));
  CHECK(plain_r.list.size() == 4 && top_boxes(plain_r.list[3].body) == "styp moof mdat moof mdat ");
}

TEST(ingest_epoch_timeline_numbers_segments_from_1970) {
  Recorder r;
  IngestConfig c = config(Interface::cmaf);  // 1 s segments, with the MPD first
  c.epoch_timeline = true;
  IngestSession s(c, r);
  std::string error;
  CHECK(s.add_track(track("video"), &error));
  const uint64_t t0 = 1765000000ull * 90000;  // decode times are capture times: ticks since 1970
  CHECK(s.start(t0, kNow, &error));
  Bytes frame = from_hex("00000002 6588");
  for (uint64_t i = 0; i < 60; i++) CHECK(s.push(0, frame.data(), frame.size(), t0 + i * 3000, i % 30 == 0, kNow, &error));
  CHECK(s.finish(t0 + 60 * 3000, kNow + 2000, &error));
  CHECK_EQ(error, "");

  // Segment K covers K × 1 s since 1970: any encoder on the same grid makes the same names.
  CHECK(r.paths() == std::vector<std::string>({"manifest.mpd", "video/init.cmfv", "video/segment-1765000000.cmfv",
                                               "video/segment-1765000001.cmfv"}));
  CHECK(r.text(0).find(" availabilityStartTime=\"1970-01-01T00:00:00.000Z\"") != std::string::npos);
  CHECK(r.text(0).find(" startNumber=\"0\" duration=\"90000\"/>") != std::string::npos);
  // prft: the NTP time IS the media time.
  CHECK_EQ(payload_hex(r.list[2].body, "prft"), "00000001" "ecde41c0" "00000000" "0000907925d29400");

  // Decode times from a camera's own clock (0 at boot) are not an epoch timeline.
  Recorder r2;
  IngestSession wrong(c, r2);
  CHECK(wrong.add_track(track("video"), &error));
  CHECK(!wrong.start(0, kNow, &error));
  CHECK(error.find("must count from 1970") != std::string::npos);
}

TEST(ingest_avc3_track_carries_parameter_sets_before_keyframes) {
  Recorder r;
  IngestSession s(config(Interface::hls), r);
  TrackConfig t = track("video");
  t.video.avc3 = true;
  std::string error;
  CHECK(s.add_track(t, &error) && record(s, 1, &error, 60));
  CHECK_EQ(error, "");
  // The header says avc3, and so do the manifests.
  CHECK(top_boxes(r.list[0].body) == "ftyp moov ");
  CHECK(payload_hex(r.list[0].body, "avc3") != "");
  bool master = false;
  for (size_t i = 0; i < r.list.size(); i++)
    if (r.list[i].path == "master.m3u8") master = r.text(i).find("CODECS=\"avc3.42C01E\"") != std::string::npos;
  CHECK(master);
  // The keyframe's sample starts with the SPS (27 bytes) and the PPS, length-prefixed.
  const std::string seg = to_hex(r.list[1].body.data(), r.list[1].body.size());
  CHECK(seg.find("0000001b6742c01e") != std::string::npos);
  CHECK(seg.find("0000000468ce3c80" "000000026588") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Step C1.15c2 — input loss: filler, and slat.
// ---------------------------------------------------------------------------

namespace {

// A "camera" whose frames are real H.264 (filler pictures of its own: a grey IDR every
// `gop` frames, repeats between), so the session's filler can read their slice headers.
struct Camera {
  std::optional<mp4::FillerFrames> h264 = mp4::FillerFrames::make(track("video").video.sps, track("video").video.pps);
  Bytes frame;
  const Bytes& at(uint64_t i, uint64_t gop = 30) {
    if (i % gop == 0) h264->grey(frame);
    else h264->repeat(frame);
    return frame;
  }
};

bool has_brand(const Bytes& segment, const char* brand) {
  return payload_hex(segment, "styp").find(to_hex(reinterpret_cast<const uint8_t*>(brand), 4)) != std::string::npos;
}

}  // namespace

TEST(ingest_fills_a_gap_frozen_then_grey_segments_marked_slat) {
  // 1 s segments, 30 fps, a keyframe every second. Real frames for 1.5 s; then the camera is
  // silent and a timer calls fill() up to 4.2 s; frames come back at 4.2 s — dropped until the
  // keyframe at 5 s; the recording ends at 6 s.
  Recorder r;
  IngestConfig c = config(Interface::cmaf);
  c.cmaf_mpd = false;
  std::vector<mp4::SegmentInfo> made;
  c.on_segment = [&](const SegmentUpload& su, Upload&) { made.push_back(su.segment); };
  IngestSession s(c, r);
  Camera camera;
  std::string error;
  CHECK(s.add_track(track("video"), &error) && s.start(0, kNow, &error));
  for (uint64_t i = 0; i < 45; i++) { const Bytes& f = camera.at(i); CHECK(s.push(0, f.data(), f.size(), i * 3000, i % 30 == 0, kNow, &error)); }
  CHECK(s.fill(0, 126 * 3000, kNow, &error));  // the frames at 45 .. 125
  for (uint64_t i = 126; i < 180; i++) {
    const Bytes& f = camera.at(i);
    CHECK(s.push(0, f.data(), f.size(), i * 3000, i % 30 == 0, kNow, &error));
  }
  CHECK(s.finish(180 * 3000, kNow, &error));
  CHECK_EQ(error, "");

  // Segment by segment: start (s), frames, and its brands.
  std::string seen;
  for (size_t k = 0; k < made.size(); k++) {
    const Bytes& body = r.list[k + 1].body;
    seen += std::to_string(made[k].start / 90000) + "s:" + std::to_string(made[k].frames) + (has_brand(body, "slat") ? " slat" : "") +
            (has_brand(body, "lmsg") ? " lmsg" : "") + " | ";
  }
  // 1: real. 2: half real, half the last picture frozen — not slat. 3, 4: grey IDR + repeats.
  // 5: filler — also in place of the camera's frames from 4.2 s, dropped until its keyframe at 5 s.
  // 6: real again.
  CHECK_EQ(seen, "0s:30 | 1s:30 | 2s:30 slat | 3s:30 slat | 4s:30 slat | 5s:30 lmsg | ");
  bool dropped = false;
  for (const std::string& p : s.problems()) dropped = dropped || p.find("dropped until the next keyframe") != std::string::npos;
  CHECK(dropped);
}

TEST(ingest_push_after_a_gap_fills_it_first) {
  // No timer: the camera just comes back at 3 s with a keyframe. push() sees the jump and fills.
  Recorder r;
  IngestConfig c = config(Interface::cmaf);
  c.cmaf_mpd = false;
  IngestSession s(c, r);
  Camera camera;
  std::string error;
  CHECK(s.add_track(track("video"), &error) && s.start(0, kNow, &error));
  for (uint64_t i = 0; i < 120; i++) {
    if (i >= 45 && i < 90) continue;  // 1.5 s to 3 s: nothing
    const Bytes& f = camera.at(i);
    CHECK(s.push(0, f.data(), f.size(), i * 3000, i % 30 == 0, kNow, &error));
  }
  CHECK(s.finish(120 * 3000, kNow, &error));
  CHECK_EQ(error, "");
  CHECK_EQ(r.list.size(), size_t(5));  // header + 4 segments
  if (r.list.size() != 5) return;
  CHECK(!has_brand(r.list[2].body, "slat"));  // 1–2 s: real, then frozen
  CHECK(has_brand(r.list[3].body, "slat"));   // 2–3 s: filler only
  CHECK(!has_brand(r.list[4].body, "slat"));  // 3–4 s: the camera again

  // A CABAC stream cannot get filler: the gap stays a gap, and it is said so.
  TrackConfig cabac = track("video");
  h264::Pps p = *h264::parse_pps(h264::unescape_rbsp(cabac.video.pps.data() + 1, cabac.video.pps.size() - 1));
  p.cabac = true;
  Bytes rbsp = h264::write_pps(p);
  cabac.video.pps = {0x68};
  Bytes escaped = h264::escape_rbsp(rbsp.data(), rbsp.size());
  cabac.video.pps.insert(cabac.video.pps.end(), escaped.begin(), escaped.end());
  Recorder r2;
  IngestSession s2(c, r2);
  CHECK(s2.add_track(cabac, &error) && s2.start(0, kNow, &error));
  Bytes frame = from_hex("00000002 6588");
  CHECK(s2.push(0, frame.data(), frame.size(), 0, true, kNow, &error));
  CHECK(!s2.fill(0, 90000, kNow, &error));
  CHECK(error.find("CABAC") != std::string::npos);
  CHECK(s2.push(0, frame.data(), frame.size(), 90000, true, kNow, &error));
  CHECK(s2.problems().size() == 1 && s2.problems()[0].find("no filler") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Step C1.18b — segments sent while they are being made.
// ---------------------------------------------------------------------------

namespace {

// A streaming sink: whole uploads as before, and streamed ones as begin / body / end. Notes how
// many frames had been pushed when each streamed upload got its first body bytes.
struct StreamRecorder : StreamingUploadSink {
  struct Streamed {
    std::string path;
    Bytes body;
    size_t frames_at_first_body = 0;
    bool ended = false;
  };
  std::vector<Upload> whole;
  std::vector<Streamed> streamed;
  std::string events;  // "W path" whole, "B path" begin, "E path" end
  size_t frames = 0;    // set by the test as it pushes
  uint64_t fail_body_at = 0;
  bool upload(Upload&& u, std::string*) override {
    events += "W " + u.path + " | ";
    whole.push_back(std::move(u));
    return true;
  }
  uint64_t begin(Upload&& head, std::string*) override {
    events += "B " + head.path + " | ";
    streamed.push_back({head.path, {}, 0, false});
    return streamed.size();
  }
  bool body(uint64_t id, const uint8_t* d, size_t n, std::string* error) override {
    if (fail_body_at && id == fail_body_at) return *error = "connection lost", false;
    Streamed& s = streamed[id - 1];
    if (s.body.empty()) s.frames_at_first_body = frames;
    s.body.insert(s.body.end(), d, d + n);
    return true;
  }
  bool end(uint64_t id, std::string*) override {
    events += "E " + streamed[id - 1].path + " | ";
    streamed[id - 1].ended = true;
    return true;
  }
};

}  // namespace

TEST(ingest_streams_segments_while_they_are_made) {
  // Interface-1, 1 s segments of 250 ms chunks, 3 s of video — streamed, and the same whole.
  IngestConfig c = config(Interface::cmaf);
  c.cmaf_mpd = false;
  c.segments.chunk_ms = 250;
  StreamRecorder s;
  Recorder whole;
  IngestSession streamed(c, s), plain(c, whole);
  CHECK(streamed.streaming() && !plain.streaming());
  std::string error;
  CHECK(streamed.add_track(track("video"), &error) && plain.add_track(track("video"), &error));
  CHECK(streamed.start(0, kNow, &error) && plain.start(0, kNow, &error));
  Bytes frame = from_hex("00000002 6588");
  for (uint64_t i = 0; i < 90; i++) {
    s.frames = i;
    CHECK(streamed.push(0, frame.data(), frame.size(), i * 3000, i % 30 == 0, kNow, &error));
    CHECK(plain.push(0, frame.data(), frame.size(), i * 3000, i % 30 == 0, kNow, &error));
  }
  CHECK(streamed.finish(90 * 3000, kNow, &error) && plain.finish(90 * 3000, kNow, &error));
  CHECK_EQ(error, "");

  // The header whole; every segment begins with its segment, ends with it.
  CHECK_EQ(s.events, "W video/init.cmfv | B video/segment-1.cmfv | E video/segment-1.cmfv | B video/segment-2.cmfv | "
                     "E video/segment-2.cmfv | B video/segment-3.cmfv | E video/segment-3.cmfv | ");
  CHECK_EQ(streamed.uploads(), uint64_t(4));
  if (s.streamed.size() != 3 || whole.list.size() != 4) return;
  // Bytes left one chunk in: segment 1 (frames 0-29) had body bytes when frame 8 was pushed —
  // the first 250 ms chunk (frames 0-7) closes when frame 8 comes. Not at frame 30, its end.
  CHECK_EQ(s.streamed[0].frames_at_first_body, size_t(8));
  CHECK_EQ(s.streamed[1].frames_at_first_body, size_t(38));
  // The same bytes as whole segments — but for where the last one says lmsg.
  CHECK(s.streamed[0].body == whole.list[1].body);
  CHECK(s.streamed[1].body == whole.list[2].body);
  const Bytes& last = s.streamed[2].body;
  CHECK_EQ(last.size(), whole.list[3].body.size());  // 4 bytes moved, not added
  CHECK(!has_brand(last, "lmsg"));                   // not in the first styp: it left before finish()
  bool in_last_chunk = false;
  mp4::walk(last.data(), last.size(), [&](const mp4::Box& b) {
    if (b.depth == 0 && b.type == mp4::fourcc("styp") && b.payload[0] == 'c')  // a cmfl styp
      in_last_chunk = to_hex(b.payload, b.payload_size).find("6c6d7367") != std::string::npos;
  });
  CHECK(in_last_chunk);
  CHECK(has_brand(whole.list[3].body, "lmsg"));  // whole: in the first styp, as before
}

TEST(ingest_streams_only_what_can_stream) {
  // A protocol header that needs the segment's duration (Matter's HLS X-EXTINF-duration): the
  // segments go whole, though the sink could stream.
  IngestConfig c = config(Interface::hls);
  c.on_segment = [](const SegmentUpload& su, Upload& u) { u.headers.push_back({"x-duration", std::to_string(su.segment.duration)}); };
  StreamRecorder s;
  IngestSession hls(c, s);
  CHECK(!hls.streaming());
  std::string error;
  CHECK(hls.add_track(track("video"), &error) && record(hls, 1, &error));
  CHECK(s.streamed.empty() && s.whole.size() == 8);  // init, 3 segments, 3 playlists, the multivariant
  // Filler while streaming: its segments still say slat — known when they start.
  IngestConfig f = config(Interface::cmaf);
  f.cmaf_mpd = false;
  StreamRecorder fs;
  IngestSession gap(f, fs);
  Camera camera;
  CHECK(gap.add_track(track("video"), &error) && gap.start(0, kNow, &error));
  for (uint64_t i = 0; i < 45; i++) CHECK(gap.push(0, camera.at(i).data(), camera.at(i).size(), i * 3000, i % 30 == 0, kNow, &error));
  CHECK(gap.fill(0, 90 * 3000, kNow, &error));
  for (uint64_t i = 90; i < 120; i++) CHECK(gap.push(0, camera.at(i).data(), camera.at(i).size(), i * 3000, i % 30 == 0, kNow, &error));
  CHECK(gap.finish(120 * 3000, kNow, &error));
  std::string slat;
  for (const auto& st : fs.streamed) slat += has_brand(st.body, "slat") ? "S" : ".";
  CHECK_EQ(slat, "..S.");  // 0-1 s real, 1-2 s real + frozen, 2-3 s filler, 3-4 s real
  // A failing streamed upload stops the session, as a failing whole one does.
  StreamRecorder bad;
  bad.fail_body_at = 1;
  IngestSession broken(f, bad);
  CHECK(broken.add_track(track("video"), &error) && broken.start(0, kNow, &error));
  Bytes frame = from_hex("00000002 6588");
  bool ok = true;
  for (uint64_t i = 0; ok && i < 60; i++) ok = broken.push(0, frame.data(), frame.size(), i * 3000, i % 30 == 0, kNow, &error);
  CHECK(!ok && error.find("connection lost") != std::string::npos);
}
