// Step C1.15e — Matter's Push AV rules on top of the generic library
// (examples/matter_push_av). The expected upload lists are the spec's own
// examples (PushAVStreamTransport.adoc, "S:line"), paths relative to the
// publishing point. The spec's examples with audio wait for audio (C1.28).

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "../examples/matter_push_av/matter_push_av.h"
#include "core/bytes.h"
#include "test.h"

using namespace wr;
using namespace matter_push_av;

namespace {

struct Recorder : ingest::UploadSink {
  std::vector<ingest::Upload> list;
  bool upload(ingest::Upload&& u, std::string*) override {
    list.push_back(std::move(u));
    return true;
  }
  std::vector<std::string> paths() const {
    std::vector<std::string> out;
    for (const auto& u : list) out.push_back(u.path);
    return out;
  }
  std::string text(size_t i) const { return std::string(list[i].body.begin(), list[i].body.end()); }
  std::string header(size_t i, const std::string& name) const {
    for (const auto& h : list[i].headers)
      if (h.first == name) return h.second;
    return "";
  }
};

const int64_t kNow = 1765000000000;

VideoStream stream(const std::string& name, uint32_t track_id = 1) {
  VideoStream v;
  v.name = name;
  v.track.video.track_id = track_id;
  v.track.video.sps = from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724");
  v.track.video.pps = from_hex("68ce3c80");
  v.track.bandwidth = 2000000;
  v.track.frame_rate_milli = 30000;
  return v;
}

// 1 s segments; a camera at 30 fps with a keyframe every second, on every stream in step.
// The wall clock moves with the video, so a session of `session_ms` rolls over on time.
TransportConfig config(CmafInterface i, std::vector<std::string> names = {"video"}, uint32_t session_ms = 300000) {
  TransportConfig c;
  c.options.interface = i;
  c.options.segment_duration_ms = 1000;
  for (size_t k = 0; k < names.size(); k++) c.video.push_back(stream(names[k], uint32_t(k + 1)));
  c.max_session_ms = session_ms;
  return c;
}

bool record(Transport& t, size_t streams, uint64_t seconds, std::string* error, uint64_t trigger_at = 0) {
  const uint64_t tick = 3000;
  Bytes frame = from_hex("00000002 6588");
  if (!t.start(0, kNow, error)) return false;
  for (uint64_t i = 0; i < seconds * 30; i++) {
    if (trigger_at && i == trigger_at) t.new_session();
    for (size_t s = 0; s < streams; s++)
      if (!t.push(s, frame.data(), frame.size(), i * tick, i % 30 == 0, kNow + int64_t(i * tick / 90), error)) return false;
  }
  return t.finish(seconds * 90000, kNow + int64_t(seconds * 1000), error);
}

using Paths = std::vector<std::string>;

bool same(const Paths& got, const Paths& want) {
  if (got == want) return true;
  std::printf("      got:\n");
  for (const auto& p : got) std::printf("        %s\n", p.c_str());
  return false;
}

// One session of a single track "video", with three segments, per interface.
Paths session(uint64_t n, CmafInterface i) {
  const std::string s = "session_" + std::to_string(n) + "/";
  const Paths segments = {s + "video/segment_1001.m4s", s + "video/segment_1002.m4s", s + "video/segment_1003.m4s"};
  Paths p;
  if (i == CmafInterface::interface2_hls) p = {s + "index.m3u8", s + "video/index.m3u8"};
  if (i == CmafInterface::interface2_dash) p = {s + "index.mpd"};
  p.push_back(s + "video/video.init");
  p.insert(p.end(), segments.begin(), segments.end());
  if (i == CmafInterface::interface2_hls) p.push_back(s + "video/index.m3u8");
  if (i == CmafInterface::interface2_dash) p.push_back(s + "index.mpd");
  return p;
}

}  // namespace

TEST(matter_single_track_uploads_as_the_spec_lists_them) {
  // Interface-1 S:279-282, HLS S:335-341, DASH S:415-420.
  for (CmafInterface i : {CmafInterface::interface1, CmafInterface::interface2_hls, CmafInterface::interface2_dash}) {
    Recorder r;
    Transport t(config(i), r);
    std::string error;
    CHECK(record(t, 1, 3, &error));
    CHECK_EQ(error, "");
    CHECK(same(r.paths(), session(1, i)));
  }
}

TEST(matter_sessions_repeat_init_and_manifests_and_restart_at_1001) {
  // Three sessions (S:315-328, S:386-408, S:457-476): here three seconds each instead of five
  // minutes. Each session is whole on its own: manifests, init, segments from 1001.
  for (CmafInterface i : {CmafInterface::interface1, CmafInterface::interface2_hls, CmafInterface::interface2_dash}) {
    Recorder r;
    Transport t(config(i, {"video"}, 3000), r);
    std::string error;
    CHECK(record(t, 1, 9, &error));
    CHECK_EQ(error, "");
    Paths want;
    for (uint64_t n = 1; n <= 3; n++) {
      Paths s = session(n, i);
      want.insert(want.end(), s.begin(), s.end());
    }
    CHECK(same(r.paths(), want));
    CHECK_EQ(t.sessions(), uint64_t(3));
    CHECK_EQ(t.session_number(), uint64_t(3));  // to persist, with session_started_ms()
  }
  // The persisted number goes on: a transport that last used session 7 starts with 8.
  Recorder r;
  TransportConfig c = config(CmafInterface::interface1);
  c.session_number = 8;
  Transport t(c, r);
  std::string error;
  CHECK(record(t, 1, 1, &error) && r.list[0].path == "session_8/video/video.init");
}

TEST(matter_two_video_streams_take_turns_as_the_spec_lists_them) {
  // The spec's multi-stream examples (S:299-310, S:363-381) without their audio track.
  Recorder r1;
  Transport t1(config(CmafInterface::interface1, {"video1", "video2"}), r1);
  std::string error;
  CHECK(record(t1, 2, 3, &error));
  CHECK(same(r1.paths(), {"session_1/video1/video1.init", "session_1/video2/video2.init",                      //
                          "session_1/video1/segment_1001.m4s", "session_1/video2/segment_1001.m4s",            //
                          "session_1/video1/segment_1002.m4s", "session_1/video2/segment_1002.m4s",            //
                          "session_1/video1/segment_1003.m4s", "session_1/video2/segment_1003.m4s"}));

  Recorder r2;
  Transport t2(config(CmafInterface::interface2_hls, {"video1", "video2"}), r2);
  CHECK(record(t2, 2, 3, &error));
  CHECK(same(r2.paths(), {"session_1/index.m3u8",                                                             //
                          "session_1/video1/index.m3u8", "session_1/video2/index.m3u8",                       //
                          "session_1/video1/video1.init", "session_1/video2/video2.init",                     //
                          "session_1/video1/segment_1001.m4s", "session_1/video2/segment_1001.m4s",           //
                          "session_1/video1/segment_1002.m4s", "session_1/video2/segment_1002.m4s",           //
                          "session_1/video1/segment_1003.m4s", "session_1/video2/segment_1003.m4s",           //
                          "session_1/video1/index.m3u8", "session_1/video2/index.m3u8"}));
  // S:185: the server counts the tracks by the multivariant playlist's EXT-X-STREAM-INF lines.
  const std::string master = r2.text(0);
  size_t n = 0;
  for (size_t at = master.find("#EXT-X-STREAM-INF"); at != std::string::npos; at = master.find("#EXT-X-STREAM-INF", at + 1)) n++;
  CHECK_EQ(n, size_t(2));
}

TEST(matter_hls_playlists_and_the_extinf_header) {
  Recorder r;
  Transport t(config(CmafInterface::interface2_hls), r);
  std::string error;
  CHECK(record(t, 1, 3, &error));
  if (r.list.size() != 7) return;
  // S:173: the first media playlist says EVENT and lists nothing.
  const std::string first = r.text(1);
  CHECK(first.find("#EXT-X-PLAYLIST-TYPE:EVENT") != std::string::npos);
  CHECK(first.find("#EXT-X-ENDLIST") == std::string::npos);
  CHECK(first.find("#EXTINF") == std::string::npos);
  CHECK(first.find("#EXT-X-MAP:URI=\"video.init\"") != std::string::npos);
  // S:180: the last one lists every segment, ENDLIST as the last line.
  const std::string last = r.text(6);
  CHECK(last.find("#EXTINF:1.00000,\nsegment_1001.m4s") != std::string::npos);
  CHECK(last.find("segment_1003.m4s") != std::string::npos);
  CHECK(last.size() > 15 && last.compare(last.size() - 15, 15, "#EXT-X-ENDLIST\n") == 0);
  // S:179: every segment carries its #EXTINF duration; nothing else does.
  CHECK_EQ(r.header(3, "X-EXTINF-duration"), "1.00000");
  CHECK_EQ(r.header(5, "X-EXTINF-duration"), "1.00000");
  CHECK_EQ(r.header(2, "X-EXTINF-duration"), "");  // the init
  CHECK_EQ(r.header(1, "X-EXTINF-duration"), "");  // a playlist
  // S:101-107: segments are video/iso.segment.
  CHECK_EQ(r.list[3].content_type, "video/iso.segment");

  Recorder d;
  Transport dash(config(CmafInterface::interface2_dash), d);
  CHECK(record(dash, 1, 3, &error));
  CHECK(d.header(2, "X-EXTINF-duration").empty());  // HLS only
}

TEST(matter_dash_manifest_dynamic_first_static_last) {
  Recorder r;
  Transport t(config(CmafInterface::interface2_dash), r);
  std::string error;
  CHECK(record(t, 1, 3, &error));
  if (r.list.size() != 6) return;
  // S:153: dynamic, with a SegmentTemplate. S:158: static, with a SegmentTimeline of every segment.
  CHECK(r.text(0).find("type=\"dynamic\"") != std::string::npos);
  CHECK(r.text(0).find("<SegmentTemplate") != std::string::npos);
  CHECK(r.text(0).find("startNumber=\"1001\"") != std::string::npos);
  // C1.25c: the track name written in, as upstream's camera does (SmartThings matches names
  // literally); $Number$ stays for the player.
  CHECK(r.text(0).find("media=\"video/segment_$Number$.m4s\"") != std::string::npos);
  CHECK(r.text(0).find("initialization=\"video/video.init\"") != std::string::npos);
  CHECK(r.text(5).find("media=\"video/segment_$Number$.m4s\"") != std::string::npos);
  CHECK(r.text(5).find("initialization=\"video/video.init\"") != std::string::npos);
  CHECK(r.text(5).find("$RepresentationID$") == std::string::npos);
  CHECK(r.text(0).find("<Representation id=\"video\"") != std::string::npos);
  CHECK(r.text(5).find("type=\"static\"") != std::string::npos);
  CHECK(r.text(5).find("<S t=\"0\" d=\"90000\" r=\"2\"/>") != std::string::npos);

  // C1.25c, upstream_style: the last MPD as upstream's camera uploads it (FFmpeg): one nominal
  // duration, no timeline, mimeType on the Representation.
  Recorder u;
  TransportConfig uc = config(CmafInterface::interface2_dash);
  uc.upstream_style = true;
  Transport ut(uc, u);
  CHECK(record(ut, 1, 3, &error));
  if (u.list.size() != 6) return;
  CHECK(u.text(5).find("type=\"static\"") != std::string::npos);
  CHECK(u.text(5).find("duration=\"90000\"") != std::string::npos);
  CHECK(u.text(5).find("<SegmentTimeline>") == std::string::npos);
  CHECK(u.text(5).find("<Representation id=\"video\" mimeType=\"video/mp4\"") != std::string::npos);
  CHECK(u.text(5).find("initialization=\"video/video.init\"") != std::string::npos);
  // ... and a sidx in each segment (upstream_style), none in the spec's form.
  auto has_sidx = [](const std::vector<uint8_t>& b) {
    const char k[] = {'s', 'i', 'd', 'x'};
    return std::search(b.begin(), b.end(), k, k + 4) != b.end();
  };
  for (size_t i = 2; i <= 4; i++) {
    CHECK(has_sidx(u.list[i].body));
    CHECK(!has_sidx(r.list[i].body));
  }
}

TEST(matter_trigger_starts_a_new_session_at_the_next_segment) {
  // S:127: every trigger activation starts a new session. Triggered at 1.5 s: the session
  // ends at the next segment boundary (2 s), and session 2 begins there.
  Recorder r;
  Transport t(config(CmafInterface::interface1), r);
  std::string error;
  CHECK(record(t, 1, 4, &error, 45));
  CHECK(same(r.paths(), {"session_1/video/video.init", "session_1/video/segment_1001.m4s", "session_1/video/segment_1002.m4s",
                         "session_2/video/video.init", "session_2/video/segment_1001.m4s", "session_2/video/segment_1002.m4s"}));
}

TEST(matter_refuses_what_the_spec_does_not_allow) {
  std::string error;
  auto refused = [&](TransportConfig c, const char* expected) {
    CHECK(!Transport::validate(c, &error));
    if (error.find(expected) == std::string::npos) std::printf("      got: %s\n", error.c_str());
    CHECK(error.find(expected) != std::string::npos);
  };
  refused(config(CmafInterface::interface1, {"a_name_longer_than_16"}), "1 to 16 characters");
  refused(config(CmafInterface::interface1, {"video", "video"}), "SHALL be unique");
  refused(config(CmafInterface::interface2_dash, {"video1", "video2"}), "several Representations");
  TransportConfig c = config(CmafInterface::interface1);
  c.session_number = 0;
  refused(c, "starts at 1");
  c = config(CmafInterface::interface1);
  c.options.segment_duration_ms = 400;
  refused(c, "500 to 65500");
  c = config(CmafInterface::interface1);
  c.options.chunk_duration_ms = 600;
  refused(c, "SegmentDuration / 2");
  c = config(CmafInterface::interface1, {"video"}, 600000);
  refused(c, "five minutes");
  CHECK(Transport::validate(config(CmafInterface::interface2_hls, {"video1", "video2"}), &error));

  // S:1226: SegmentDuration must be a multiple of the keyframe interval.
  c = config(CmafInterface::interface1);
  c.video[0].track.keyframe_interval_ms = 3000;
  Recorder r;
  Transport t(c, r);
  CHECK(!t.start(0, kNow, &error));
  CHECK(error.find("not a multiple of the keyframe interval") != std::string::npos);
}

TEST(matter_chunk_overhead_against_the_spec_figure) {
  // S:774: "Each chunk results in an additional 144 bytes of overhead." Ours, measured: the same
  // three seconds with 500 ms chunks (one more chunk per segment) and without.
  auto bytes = [](uint16_t chunk_ms, bool dash_if_extras) {
    Recorder r;
    TransportConfig c = config(CmafInterface::interface1);
    c.options.chunk_duration_ms = chunk_ms;
    c.producer_times = c.mark_chunks = dash_if_extras;
    Transport t(c, r);
    std::string error;
    record(t, 1, 3, &error);
    size_t n = 0;
    for (size_t i = 1; i < r.list.size(); i++) n += r.list[i].body.size();
    return n;
  };
  // Per extra chunk: moof + mdat header alone (104), and with DASH-IF's prft (32) and styp cmfl
  // (20): 156 — around Matter's 144, which counts neither exactly.
  const size_t bare = (bytes(500, false) - bytes(0, false)) / 3, ingest = (bytes(500, true) - bytes(0, true)) / 3;
  std::printf("      per chunk: %zu bytes (moof + mdat), %zu with prft and styp; Matter's figure: 144\n", bare, ingest);
  CHECK_EQ(bare, size_t(104));
  CHECK_EQ(ingest, bare + 32 + 20);
}

TEST(matter_reference_server_option_writes_its_older_hls_rule) {
  // C1.15f: Matter's reference server refuses the spec's EVENT playlists (seen live). The option
  // writes what it checks — no type first, VOD at the end — and changes nothing else.
  Recorder spec, server;
  TransportConfig c = config(CmafInterface::interface2_hls);
  Transport a(c, spec);
  c.reference_server = true;
  Transport b(c, server);
  std::string error;
  CHECK(record(a, 1, 3, &error) && record(b, 1, 3, &error));
  CHECK(spec.paths() == server.paths());
  if (server.list.size() != 7) return;
  CHECK(server.text(1).find("#EXT-X-PLAYLIST-TYPE") == std::string::npos);
  CHECK(server.text(6).find("#EXT-X-PLAYLIST-TYPE:VOD") != std::string::npos);
  CHECK(server.text(6).size() > 15 && server.text(6).compare(server.text(6).size() - 15, 15, "#EXT-X-ENDLIST\n") == 0);
  CHECK(spec.text(1).find("#EXT-X-PLAYLIST-TYPE:EVENT") != std::string::npos);  // the default stays the spec
  CHECK(spec.list[3].body == server.list[3].body);                              // segments untouched
}
