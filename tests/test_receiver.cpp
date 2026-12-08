// Step C1.18c — the receiving side of DASH-IF Live Media Ingest
// (src/ingest/receiver.h): our own uploads, on every interface, are taken;
// what DASH-IF §5.3 says a receiver refuses, is refused, with its status.

#include <string>
#include <vector>

#include "core/bytes.h"
#include "ingest/ingest.h"
#include "ingest/receiver.h"
#include "test.h"

using namespace wr;
using namespace wr::ingest;

namespace {

const std::string kPoint = "/ingest/cam1/";

// Hands every upload of a session to a Receiver, as the HTTP server would.
struct ToReceiver : UploadSink {
  Receiver receiver{ReceiverConfig{{kPoint}}};
  std::vector<Upload> list;
  std::vector<Verdict> verdicts;
  bool upload(Upload&& u, std::string* error) override {
    Verdict v = receiver.handle(u.method == Method::post ? "POST" : "PUT", kPoint + u.path, u.content_type, u.body);
    verdicts.push_back(v);
    list.push_back(std::move(u));
    if (v.status >= 300) *error = std::to_string(v.status) + " " + v.reason;
    return v.status < 300;
  }
};

TrackConfig track(const std::string& id) {
  TrackConfig t;
  t.id = id;
  t.video.track_id = 1;
  t.video.sps = from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724");
  t.video.pps = from_hex("68ce3c80");
  t.bandwidth = 2000000;
  t.frame_rate_milli = 30000;
  return t;
}

const int64_t kNow = 1765000000000;

// 3 s of a 30 fps camera, a keyframe every second, into 1 s segments.
bool record(Interface i, ToReceiver& sink, std::string* error, Method m = Method::put) {
  IngestConfig c;
  c.interface = i;
  c.method = m;
  c.segments.segment_ms = 1000;
  IngestSession s(c, sink);
  if (!s.add_track(track("video"), error) || !s.start(0, kNow, error)) return false;
  const Bytes frame = from_hex("00000002 6588");
  for (uint64_t f = 0; f < 90; f++)
    if (!s.push(0, frame.data(), frame.size(), f * 3000, f % 30 == 0, kNow + int64_t(f) * 33, error)) return false;
  return s.finish(90 * 3000, kNow + 90 * 33, error);
}

Bytes text(const std::string& s) { return Bytes(s.begin(), s.end()); }

}  // namespace

TEST(receiver_takes_our_uploads_on_every_interface) {
  for (Interface i : {Interface::cmaf, Interface::dash, Interface::hls}) {
    ToReceiver sink;
    std::string error;
    CHECK(record(i, sink, &error));
    CHECK_EQ(error, "");
    CHECK(sink.list.size() >= 4);
    CHECK(sink.receiver.problems().empty());
    for (size_t n = 0; n < sink.verdicts.size(); n++) {
      const Verdict& v = sink.verdicts[n];
      CHECK(v.action == Verdict::Action::store);
      CHECK_EQ(v.path, kPoint.substr(1) + sink.list[n].path);
      // The first upload of a path is new; a manifest sent again replaces the older one.
      bool seen = false;
      for (size_t k = 0; k < n; k++) seen = seen || sink.list[k].path == sink.list[n].path;
      CHECK_EQ(v.status, seen ? 200 : 201);
    }
  }
  // POST is an upload too (§5.2).
  ToReceiver sink;
  std::string error;
  CHECK(record(Interface::cmaf, sink, &error, Method::post));
  CHECK_EQ(error, "");
}

TEST(receiver_refuses_what_dash_if_says_a_receiver_refuses) {
  ToReceiver sink;
  std::string error;
  CHECK(record(Interface::cmaf, sink, &error));  // video/init.cmfv, segments 1..3
  if (sink.list.size() < 5) return;
  const Bytes header = sink.list[1].body, segment = sink.list[2].body;
  Receiver r(ReceiverConfig{{kPoint}});
  auto status = [&](const std::string& method, const std::string& path, const std::string& type, const Bytes& body) {
    return r.handle(method, path, type, body).status;
  };
  // 412: a segment before its track's header — then the header, then the segment.
  CHECK_EQ(status("PUT", kPoint + "video/segment-1.cmfv", "video/mp4", segment), 412);
  CHECK_EQ(status("PUT", kPoint + "video/init.cmfv", "video/mp4", header), 201);
  CHECK_EQ(status("PUT", kPoint + "video/segment-1.cmfv", "video/mp4", segment), 201);
  CHECK_EQ(status("PUT", kPoint + "video/segment-1.cmfv", "video/mp4", segment), 200);  // again: replaced
  // The header is per folder: another track has none yet.
  CHECK_EQ(status("PUT", kPoint + "audio/segment-1.cmfv", "video/mp4", segment), 412);
  // 404, 403: not under the publishing point; a path no receiver should take.
  CHECK_EQ(status("PUT", "/elsewhere/video/init.cmfv", "video/mp4", header), 404);
  CHECK_EQ(status("PUT", kPoint, "video/mp4", header), 404);
  CHECK_EQ(status("PUT", kPoint + "../cam2/video/init.cmfv", "video/mp4", header), 403);
  CHECK_EQ(status("PUT", kPoint + "video//init.cmfv", "video/mp4", header), 403);
  CHECK_EQ(status("PUT", kPoint + "video/init.cmfv?x=1", "video/mp4", header), 403);
  // 415: the content type is not the one Table 6 gives the extension; none; an unknown extension.
  CHECK_EQ(status("PUT", kPoint + "video/segment-2.cmfv", "application/octet-stream", segment), 415);
  CHECK_EQ(status("PUT", kPoint + "video/segment-2.cmfv", "", segment), 415);
  CHECK_EQ(status("PUT", kPoint + "video/segment-2.bin", "video/mp4", segment), 415);
  // 400: a truncated segment, bytes that are no MP4, an MPD and a playlist that do not read; GET.
  CHECK_EQ(status("PUT", kPoint + "video/segment-2.cmfv", "video/mp4", Bytes(segment.begin(), segment.begin() + segment.size() / 2)), 400);
  CHECK_EQ(status("PUT", kPoint + "video/segment-2.cmfv", "video/mp4", text("hello")), 400);
  CHECK_EQ(status("PUT", kPoint + "manifest.mpd", "application/dash+xml", text("not xml")), 400);
  CHECK_EQ(status("PUT", kPoint + "video.m3u8", "application/vnd.apple.mpegurl", text("#EXTINF:1,\nx.m4s\n")), 400);
  CHECK_EQ(status("GET", kPoint + "video/init.cmfv", "", {}), 400);
  // A header that breaks a CMAF rule: its first byte changed so the ftyp size is wrong.
  Bytes bad = header;
  bad[3] ^= 0x01;
  CHECK_EQ(status("PUT", kPoint + "video/init.cmfv", "video/mp4", bad), 400);
  // DELETE removes (§7.1.1).
  const Verdict d = r.handle("DELETE", kPoint + "video/segment-1.cmfv", "", {});
  CHECK_EQ(d.status, 200);
  CHECK(d.action == Verdict::Action::remove);
  CHECK_EQ(d.path, "ingest/cam1/video/segment-1.cmfv");
  // Every refusal stored nothing.
  CHECK(r.problems().empty());
}

TEST(receiver_reports_a_jump_in_decode_times_but_takes_it) {
  ToReceiver sink;
  std::string error;
  CHECK(record(Interface::cmaf, sink, &error));
  if (sink.list.size() < 5) return;
  Receiver r(ReceiverConfig{{kPoint}});
  CHECK_EQ(r.handle("PUT", kPoint + "video/init.cmfv", "video/mp4", sink.list[1].body).status, 201);
  CHECK_EQ(r.handle("PUT", kPoint + "video/segment-1.cmfv", "video/mp4", sink.list[2].body).status, 201);
  CHECK_EQ(r.handle("PUT", kPoint + "video/segment-3.cmfv", "video/mp4", sink.list[4].body).status, 201);  // 2 is missing
  CHECK_EQ(r.problems().size(), size_t(1));
  if (!r.problems().empty())
    CHECK_EQ(r.problems()[0], "ingest/cam1/video/segment-3.cmfv: starts at 180000, the track's last segment ended at 90000 (a gap)");
  // A new header starts the timeline again: no problem after it.
  CHECK_EQ(r.handle("PUT", kPoint + "video/init.cmfv", "video/mp4", sink.list[1].body).status, 200);
  CHECK_EQ(r.handle("PUT", kPoint + "video/segment-2.cmfv", "video/mp4", sink.list[3].body).status, 201);
  CHECK_EQ(r.problems().size(), size_t(1));
}
