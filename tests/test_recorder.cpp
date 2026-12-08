// Step C1.20b — the recorder (src/recorder/recorder.h) over a real socket on
// 127.0.0.1 to a receiving entity in memory (upload_test_server.h): frames in
// as an encoder makes them (Annex B), uploads out; a second thread pushing; the
// queue limit; Matter's profile; a settings error.

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../examples/matter_push_av/matter_profile.h"
#include "core/bytes.h"
#include "core/loop.h"
#include "core/tcp.h"
#include "platform/platform.h"
#include "recorder/recorder.h"
#include "test.h"
#include "upload_test_server.h"

using namespace wr;
using namespace wr::recorder;
using wr::test_server::Server;

namespace {

// The test server on a real listening socket, on `loop`.
struct SocketServer {
  EventLoop& loop;
  Server server;
  TcpListener listener;
  std::unique_ptr<TcpConnection> tcp;
  uint16_t port = 0;
  explicit SocketServer(EventLoop& l, bool tls_on = false) : loop(l), server(tls_on) {
    listener.listen(0, "127.0.0.1");
    port = listener.local_addr().port();
    loop.watch_readable(listener.fd(), [this] {
      while (auto c = listener.accept()) {
        if (tcp) loop.unwatch(tcp->fd());
        tcp = std::make_unique<TcpConnection>(std::move(*c));
        server.connect();
        flush();
        loop.watch_readable(tcp->fd(), [this] { readable(); });
      }
    });
  }
  ~SocketServer() {
    if (tcp) loop.unwatch(tcp->fd());
    loop.unwatch(listener.fd());
  }
  void readable() {
    uint8_t buf[4096];
    for (;;) {
      const long n = tcp->recv(buf, sizeof buf);
      if (n == TcpConnection::kWouldBlock) break;
      if (n <= 0) {
        loop.unwatch(tcp->fd());
        tcp.reset();
        return;
      }
      server.give(Bytes(buf, buf + n));
    }
    flush();
  }
  void flush() {
    if (!tcp) return;
    Bytes out = server.take();
    if (!out.empty()) tcp->send(out.data(), out.size());
    while (tcp->has_pending() && tcp->flush()) {
    }
  }
  std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/up/"; }
};

// Frames as an encoder makes them: Annex B; the keyframe carries SPS and PPS.
const Bytes kSps = from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724");
const Bytes kPps = from_hex("68ce3c80");
Bytes frame(bool key) {
  Bytes f;
  auto nal = [&](const Bytes& n) {
    f.insert(f.end(), {0, 0, 0, 1});
    f.insert(f.end(), n.begin(), n.end());
  };
  if (key) nal(kSps), nal(kPps);
  Bytes slice(300, 0x5a);
  slice[0] = key ? 0x65 : 0x41;
  slice[1] = 0x88;
  nal(slice);
  return f;
}

// Run `loop` until `done()` or `ms` pass.
template <typename F>
bool run_until(EventLoop& loop, F done, int64_t ms) {
  const int64_t end = EventLoop::now_ms() + ms;
  std::function<void()> check = [&] {
    if (done() || EventLoop::now_ms() >= end) return loop.stop();
    loop.add_timer(5, check);
  };
  loop.add_timer(0, check);
  loop.run();
  return done();
}

struct Log {
  std::vector<Event> events;
  std::string types() const {
    std::string s;
    for (const Event& e : events)
      if (e.type != EventType::uploaded && e.type != EventType::connection) s += std::string(event_name(e.type)) + " ";
    return s;
  }
  bool has(EventType t) const {
    for (const Event& e : events)
      if (e.type == t) return true;
    return false;
  }
};

}  // namespace

TEST(recorder_records_frames_from_an_encoder_through_a_socket) {
  EventLoop loop;
  SocketServer s(loop);
  Log log;
  RecorderConfig c;
  c.url = s.url();
  c.loop = &loop;  // on this thread's loop, with the server
  c.ingest.interface = ingest::Interface::dash;
  c.ingest.segments.segment_ms = 1000;
  Recorder rec(c, [&](const Event& e) { log.events.push_back(e); });
  VideoTrack t;  // no SPS/PPS: from the first keyframe
  t.fps_milli = 30000;
  t.bitrate = 2000000;
  CHECK_EQ(rec.add_video_track(t), 0);
  CHECK(rec.start());
  // Two P-frames before the first keyframe: dropped. Then 3 s, a keyframe every second.
  int64_t us = 5000000;
  CHECK(rec.push_frame(0, frame(false).data(), frame(false).size(), us, false));
  CHECK(rec.push_frame(0, frame(false).data(), frame(false).size(), us + 33333, false));
  for (int i = 0; i < 90; i++) {
    const Bytes f = frame(i % 30 == 0);
    CHECK(rec.push_frame(0, f.data(), f.size(), us + 66666 + int64_t(i) * 33333, i % 30 == 0));
    if (i % 10 == 9) run_until(loop, [] { return false; }, 5);
  }
  CHECK(rec.stop(5000));  // on the app's loop: begins; `stopped` follows
  CHECK(run_until(loop, [&] { return log.has(EventType::stopped); }, 5000));
  CHECK_EQ(log.types(), "started stopped ");
  const auto st = rec.stats();
  CHECK_EQ(st.frames, uint64_t(90));
  CHECK_EQ(st.dropped_waiting, uint64_t(2));
  // The receiver has the header (avcC from the keyframe's own SPS/PPS), every segment, the final MPD.
  CHECK(s.server.store.count("video/init.cmfv") == 1);
  CHECK(s.server.store.count("video/segment-3.cmfv") == 1);
  CHECK(s.server.store.count("manifest.mpd") == 1);
  const std::string mpd(s.server.store["manifest.mpd"].begin(), s.server.store["manifest.mpd"].end());
  CHECK(mpd.find("type=\"static\"") != std::string::npos);  // the closing one
  CHECK(s.server.receiver.problems().empty());
}

TEST(recorder_takes_frames_from_another_thread_on_its_own_thread) {
  // The server on its own thread and loop; the recorder on its own; frames from a third.
  // Explicit stacks: a plain std::thread on ESP-IDF gets CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT
  // (3 KB) — the in-memory server (HTTP/2, the receiver's CMAF checks) overflowed it on the P4.
  EventLoop server_loop;
  SocketServer s(server_loop);
  std::thread server_thread = platform::start_thread("test_server", 16384, 5, [&] { server_loop.run(); });
  Log log;
  std::mutex log_mutex;
  RecorderConfig c;
  c.url = s.url();
  c.ingest.interface = ingest::Interface::cmaf;
  c.ingest.segments.segment_ms = 1000;
  std::atomic<uint64_t> uploaded{0};
  {
    Recorder rec(c, [&](const Event& e) {
      std::lock_guard<std::mutex> lock(log_mutex);
      log.events.push_back(e);
      if (e.type == EventType::uploaded && e.status / 100 == 2) uploaded++;
    });
    VideoTrack t;
    t.fps_milli = 30000;
    t.bitrate = 2000000;
    CHECK_EQ(rec.add_video_track(t), 0);
    CHECK(rec.start());
    std::thread camera = platform::start_thread("test_camera", 8192, 5, [&] {
      for (int i = 0; i < 60; i++) {
        const Bytes f = frame(i % 30 == 0);
        rec.push_frame(0, f.data(), f.size(), int64_t(i) * 33333, i % 30 == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    });
    camera.join();
    CHECK(rec.stop(5000));  // blocks until stopped
    CHECK_EQ(rec.stats().frames, uint64_t(60));
  }
  server_loop.post([&] { server_loop.stop(); });
  server_thread.join();
  std::lock_guard<std::mutex> lock(log_mutex);
  CHECK_EQ(log.types(), "started stopped ");
  CHECK(uploaded >= 3);  // the MPD, the header, two segments
  CHECK(s.server.store.count("video/segment-2.cmfv") == 1);
}

TEST(recorder_a_full_queue_drops_until_the_next_keyframe) {
  EventLoop loop;
  SocketServer s(loop);
  Log log;
  RecorderConfig c;
  c.url = s.url();
  c.loop = &loop;
  c.frame_queue_bytes = 3000;  // about eight frames
  c.ingest.segments.segment_ms = 1000;
  Recorder rec(c, [&](const Event& e) { log.events.push_back(e); });
  VideoTrack t;
  t.fps_milli = 30000;
  t.bitrate = 2000000;
  rec.add_video_track(t);
  CHECK(rec.start());
  // The loop does not run: the queue fills. Frame 8 or so does not fit; every frame after it
  // until the next keyframe (frame 30) is dropped too, even once there is room again.
  int taken = 0;
  for (int i = 0; i < 40; i++) {
    const Bytes f = frame(i % 30 == 0);
    if (rec.push_frame(0, f.data(), f.size(), int64_t(i) * 33333, i % 30 == 0)) taken++;
    if (i == 20) run_until(loop, [] { return false; }, 5);  // room again — but no keyframe yet
  }
  run_until(loop, [] { return false; }, 20);
  CHECK(taken < 40);
  const auto st = rec.stats();
  CHECK_EQ(st.dropped_queue, uint64_t(40 - taken));
  CHECK_EQ(st.frames, uint64_t(taken));
  CHECK(log.has(EventType::dropped));
  CHECK(!log.has(EventType::failed));  // a gap from dropped frames never ends the recording
  // Frames 30-39 (from the keyframe on) were all taken.
  CHECK(taken >= 10);
  rec.stop(3000);
  run_until(loop, [&] { return log.has(EventType::stopped); }, 3000);
}

TEST(recorder_with_matter_profile_uses_matter_names) {
  EventLoop loop;
  SocketServer s(loop);
  Log log;
  RecorderConfig c;
  c.url = s.url();
  c.loop = &loop;
  matter_push_av::TransportConfig m;
  m.options.interface = matter_push_av::CmafInterface::interface2_hls;
  m.options.segment_duration_ms = 1000;
  c.producer = matter_push_av::producer_factory(m);
  Recorder rec(c, [&](const Event& e) { log.events.push_back(e); });
  VideoTrack t;
  t.fps_milli = 30000;
  t.bitrate = 2000000;
  t.keyframe_interval_ms = 1000;
  rec.add_video_track(t);
  CHECK(rec.start());
  for (int i = 0; i < 60; i++) {
    const Bytes f = frame(i % 30 == 0);
    rec.push_frame(0, f.data(), f.size(), int64_t(i) * 33333, i % 30 == 0);
  }
  rec.stop(5000);
  CHECK(run_until(loop, [&] { return log.has(EventType::stopped); }, 5000));
  CHECK(!log.has(EventType::failed));
  CHECK(s.server.store.count("session_1/video/segment_1001.m4s") == 1);
  CHECK(s.server.store.count("session_1/video/segment_1002.m4s") == 1);
  CHECK(s.server.store.count("session_1/video/index.m3u8") == 1);
}

// Matter's profile resends like DASH-IF (Matter says nothing about retries); only the switch
// for the reference server (a certification tool) turns that off.
TEST(recorder_matter_profile_resends_the_header_unless_for_the_reference_server) {
  for (bool reference : {false, true}) {
    EventLoop loop;
    SocketServer s(loop);
    s.server.answer_first["session_1/video/segment_1001.m4s"] = {503};
    Log log;
    RecorderConfig c;
    c.url = s.url();
    c.loop = &loop;
    matter_push_av::TransportConfig m;
    m.options.interface = matter_push_av::CmafInterface::interface1;
    m.options.segment_duration_ms = 1000;
    m.reference_server = reference;
    c.producer = matter_push_av::producer_factory(m);
    Recorder rec(c, [&](const Event& e) { log.events.push_back(e); });
    VideoTrack t;
    t.fps_milli = 30000;
    t.bitrate = 2000000;
    t.keyframe_interval_ms = 1000;
    rec.add_video_track(t);
    CHECK(rec.start());
    for (int i = 0; i < 60; i++) {
      const Bytes f = frame(i % 30 == 0);
      rec.push_frame(0, f.data(), f.size(), int64_t(i) * 33333, i % 30 == 0);
      if (i % 10 == 0) run_until(loop, [] { return false; }, 5);
    }
    rec.stop(5000);
    CHECK(run_until(loop, [&] { return log.has(EventType::stopped); }, 5000));
    int inits = 0;
    for (const auto& l : s.server.log) inits += l.find("video/video.init") != std::string::npos;
    CHECK_EQ(inits, reference ? 1 : 2);  // DASH-IF: the header again after the 503
    CHECK(s.server.store.count("session_1/video/segment_1001.m4s") == 1);  // the 503 resent either way
    CHECK(!log.has(EventType::failed));
  }
}

TEST(recorder_reports_a_settings_error_as_failed) {
  EventLoop loop;
  SocketServer s(loop);
  s.server.answer_first["video/init.cmfv"] = {404};  // no publishing point
  Log log;
  RecorderConfig c;
  c.url = s.url();
  c.loop = &loop;
  c.ingest.segments.segment_ms = 1000;
  c.ingest.cmaf_mpd = false;
  Recorder rec(c, [&](const Event& e) { log.events.push_back(e); });
  VideoTrack t;
  t.fps_milli = 30000;
  t.bitrate = 2000000;
  rec.add_video_track(t);
  CHECK(rec.start());
  for (int i = 0; i < 60; i++) {
    const Bytes f = frame(i % 30 == 0);
    rec.push_frame(0, f.data(), f.size(), int64_t(i) * 33333, i % 30 == 0);
    if (i % 10 == 0) run_until(loop, [] { return false; }, 5);
  }
  CHECK(run_until(loop, [&] { return log.has(EventType::failed); }, 3000));
  CHECK(rec.failed());
  std::string why;
  for (const Event& e : log.events)
    if (e.type == EventType::failed) why = e.text;
  CHECK_EQ(why, "upload: video/init.cmfv: 404 told to");
  // Pushing after a failure is refused.
  const Bytes f = frame(true);
  CHECK(!rec.push_frame(0, f.data(), f.size(), 9000000, true));
}

TEST(recorder_refuses_what_cannot_work) {
  RecorderConfig c;
  c.url = "https://ingest.test/up";  // no '/' at the end
  Recorder rec(c, nullptr);
  std::string why;
  CHECK(!rec.start(&why));  // no track
  CHECK_EQ(why, "no track");
  CHECK_EQ(rec.add_video_track(VideoTrack{}, &why), -1);
  CHECK_EQ(why, "track video: the encoder's bitrate is needed (the manifests state it)");
  VideoTrack t;
  t.bitrate = 1000000;
  CHECK_EQ(rec.add_video_track(t), 0);
  CHECK(!rec.start(&why));
  CHECK_EQ(why, "https://ingest.test/up: a publishing point ends with '/'");
  const Bytes f = frame(true);
  CHECK(!rec.push_frame(0, f.data(), f.size(), 0, true));  // not started
}
