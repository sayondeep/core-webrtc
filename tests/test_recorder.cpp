// Steps C1.20b, C1.22 — the recorder (src/recorder/recorder.h) over a real socket on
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
#include "dash/mpd.h"
#include "platform/platform.h"
#include "recorder/recorder.h"
#include "recorder/recorder_control.h"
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
  CHECK_EQ(log.types(), "clip_started clip_ended stopped ");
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
  CHECK_EQ(log.types(), "clip_started clip_ended stopped ");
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

// ---------------------------------------------------------------------------
// C1.22: clips
// ---------------------------------------------------------------------------

namespace {

// A camera for the clip tests: 30 fps, a keyframe of its own every `gop` frames — and one
// at once when the recorder asks (unless it is told to ignore requests).
struct Camera {
  Recorder* rec = nullptr;
  int gop = 60;
  bool obey = true;
  bool asked = false;
  int requests = 0;
  int delay = 0;   // C1.25c: frames between a request and its keyframe (a real encoder: 1-2)
  int wait = 0;
  int stray = -1;  // C1.25c: a keyframe of its own at this frame of every second (a viewer's PLI)
  int64_t late_us = 0;  // C1.25c: an asked-for keyframe's capture time this much after its frame slot
  int64_t frame_no = 0;
  // Push `n` frames; returns how many the recorder took.
  int push(int n) {
    int taken = 0;
    for (int i = 0; i < n; i++, frame_no++) {
      bool now = false;
      if (obey && asked) {
        if (wait == 0) now = true;
        else wait--;
      }
      const bool key = frame_no % gop == 0 || now || (stray >= 0 && frame_no % 30 == stray);
      if (key) asked = false;
      const Bytes f = frame(key);
      const int64_t capture = frame_no * 1000000 / 30 + (now ? late_us : 0);  // exactly 30 fps
      if (rec->push_frame(0, f.data(), f.size(), capture, key)) taken++;
    }
    return taken;
  }
};

struct ClipRig {
  EventLoop loop;
  SocketServer server{loop};
  Log log;
  Camera camera;
  std::unique_ptr<Recorder> rec;
  explicit ClipRig(std::function<void(RecorderConfig&)> setup = {}) {
    RecorderConfig c;
    c.url = server.url();
    c.loop = &loop;
    c.continuous = false;
    c.ingest.segments.segment_ms = 1000;
    c.clip_folders = true;
    c.on_keyframe_needed = [this] {
      camera.requests++;
      camera.asked = true;
      camera.wait = camera.delay;
    };
    if (setup) setup(c);
    rec = std::make_unique<Recorder>(c, [this](const Event& e) { log.events.push_back(e); });
    camera.rec = rec.get();
    VideoTrack t;
    t.fps_milli = 30000;
    t.bitrate = 2000000;
    rec->add_video_track(t);
    rec->start();
  }
  void run(int64_t ms = 5) { run_until(loop, [] { return false; }, ms); }
  std::string ended(size_t n = 0) const {  // the n-th clip_ended's reason
    for (const Event& e : log.events)
      if (e.type == EventType::clip_ended && n-- == 0) return e.text;
    return "";
  }
};

}  // namespace

TEST(recorder_clip_begins_at_the_keyframe_it_asked_for_and_ends_at_its_length) {
  ClipRig r;
  // Armed, no clip: frames are not even taken.
  CHECK_EQ(r.camera.push(15), 0);
  CHECK(r.rec->begin_clip(1000));
  r.run();  // the recorder asks for a keyframe ...
  CHECK_EQ(r.camera.requests, 1);
  // ... the camera's next frame is one: the clip begins there and lasts 1 s = 30 frames.
  CHECK(r.camera.push(60) > 0);
  r.run(20);
  const auto st = r.rec->stats();
  CHECK_EQ(st.clips, uint64_t(1));
  CHECK_EQ(st.frames, uint64_t(30));
  CHECK_EQ(st.dropped_waiting, uint64_t(0));  // the asked-for keyframe came first: nothing waited
  CHECK_EQ(r.log.types(), "clip_started clip_ended ");
  CHECK_EQ(r.ended(), "its length");
  // After it, nothing is taken again.
  CHECK_EQ(r.camera.push(10), 0);
  r.rec->stop(3000);
  run_until(r.loop, [&] { return r.log.has(EventType::stopped); }, 3000);
  CHECK(r.server.server.store.count("clip_1/video/init.cmfv") == 1);
  CHECK(r.server.server.store.count("clip_1/video/segment-1.cmfv") == 1);
}

TEST(recorder_clip_is_extended_while_it_runs) {
  // extend_clip: a new length from the clip's first keyframe.
  {
    ClipRig r;
    r.rec->begin_clip(1000);
    r.run();
    r.camera.push(15);  // 0.5 s in
    r.run();
    r.rec->extend_clip(2500);
    r.run();
    r.camera.push(120);
    r.run(20);
    CHECK_EQ(r.rec->stats().frames, uint64_t(75));  // 2.5 s
    CHECK_EQ(r.ended(), "its length");
  }
  // begin_clip during a clip (another trigger): it goes on until at least that long from now.
  {
    ClipRig r;
    r.rec->begin_clip(1000);
    r.run();
    r.camera.push(24);  // 0.8 s in
    r.run();
    r.rec->begin_clip(1000);
    r.run();
    r.camera.push(120);
    r.run(20);
    CHECK_EQ(r.rec->stats().clips, uint64_t(1));     // the same clip, longer
    const uint64_t frames = r.rec->stats().frames;    // ≈ 0.77 s + 1 s
    CHECK(frames >= 53 && frames <= 55);
  }
}

TEST(recorder_matter_clips_number_their_sessions_on) {
  std::vector<uint64_t> next;
  ClipRig r([&](RecorderConfig& c) {
    matter_push_av::TransportConfig m;
    m.options.interface = matter_push_av::CmafInterface::interface1;
    m.options.segment_duration_ms = 1000;
    m.max_session_ms = 1000;  // short sessions, to see a clip split
    c.producer = matter_push_av::producer_factory(m, [&](uint64_t n) { next.push_back(n); });
  });
  r.camera.gop = 30;  // a keyframe every second: sessions can split there
  // Clip 1: 2.5 s → sessions 1, 2, 3. Clip 2: session 4.
  r.rec->begin_clip(2500);
  r.run();
  r.camera.push(90);
  r.run(20);
  r.rec->begin_clip(500);
  r.run();
  r.camera.push(30);
  r.run(20);
  r.rec->stop(3000);
  run_until(r.loop, [&] { return r.log.has(EventType::stopped); }, 3000);
  CHECK(!r.log.has(EventType::failed));
  CHECK_EQ(r.rec->stats().clips, uint64_t(2));
  for (int s = 1; s <= 4; s++)
    CHECK(r.server.server.store.count("session_" + std::to_string(s) + "/video/segment_1001.m4s") == 1);
  CHECK(next == std::vector<uint64_t>({4, 5}));  // what the app persists after each clip
}

TEST(recorder_clip_waits_for_a_keyframe_that_was_not_made_on_request) {
  ClipRig r;
  r.camera.obey = false;  // an encoder that ignores the request
  r.camera.gop = 30;
  r.camera.push(5);
  r.rec->begin_clip(500);
  r.run();
  r.camera.push(60);
  r.run(20);
  // Frames 5..29 waited; the clip began at the encoder's own keyframe (frame 30).
  CHECK_EQ(r.rec->stats().dropped_waiting, uint64_t(25));
  CHECK_EQ(r.rec->stats().frames, uint64_t(15));
}

// C1.25c: keyframes asked for at every segment boundary — segments start on their grid points, so
// the last MPD can state one nominal duration (exact to 1.5 frames); judged by that MPD itself.
namespace {
struct GridRun {
  std::string mpd;  // the last MPD of the clip
  int requests = 0;
  uint32_t segment_ms = 2000;
  bool nominal() const {
    return mpd.find("duration=\"" + std::to_string(segment_ms * 90) + "\"") != std::string::npos &&
           mpd.find("<SegmentTimeline>") == std::string::npos;
  }
};
// A 6 s clip of 2 s segments at 30 fps. `setup` adjusts the recorder and the camera; `extend_at`:
// begin_clip(2000) again after that many frames (0: never).
GridRun grid_run(std::function<void(RecorderConfig&)> setup, std::function<void(Camera&)> camera, int64_t length_ms = 6000,
                 int extend_at = 0, uint32_t segment_ms = 2000) {
  ClipRig r([&](RecorderConfig& c) {
    c.ingest.interface = ingest::Interface::dash;
    c.ingest.segments.segment_ms = segment_ms;
    c.ingest.mpd_final_nominal = true;
    if (setup) setup(c);
  });
  r.camera.gop = 100000;  // no keyframes of its own unless a case wants them
  if (camera) camera(r.camera);
  r.rec->begin_clip(length_ms);
  r.run();
  for (int i = 0; i < 240; i++) {  // frame by frame: the camera sees each request before its next frame
    r.camera.push(1);
    r.run(1);
    if (extend_at && i + 1 == extend_at) {
      r.rec->begin_clip(2000);
      r.run();
    }
  }
  r.run(20);
  r.rec->stop(3000);
  run_until(r.loop, [&] { return r.log.has(EventType::stopped); }, 3000);
  GridRun g;
  g.segment_ms = segment_ms;
  g.requests = r.camera.requests;
  auto it = r.server.server.store.find("clip_1/manifest.mpd");
  if (it != r.server.server.store.end()) g.mpd.assign(it->second.begin(), it->second.end());
  return g;
}
}  // namespace

TEST(recorder_clip_asks_for_a_keyframe_at_every_segment_boundary) {
  auto align = [](int64_t lead_ms, uint32_t early_ms = 0) {
    return [=](RecorderConfig& c) {
      c.keyframe_every_ms = 2000;
      c.keyframe_lead_ms = lead_ms;
      c.ingest.segments.early_keyframe_ms = early_ms;
    };
  };
  // Not asked: the encoder's own keyframe every 1.5 s cuts the segments off their grid -> timeline.
  GridRun off = grid_run({}, [](Camera& k) { k.gop = 45; });
  CHECK_EQ(off.requests, 1);
  CHECK(!off.mpd.empty() && !off.nominal());
  // Asked one frame ahead of a camera that obeys at once: the clip's keyframe, 2 s and 4 s (none for
  // 6 s: the clip ends there) -> every segment on its grid -> one nominal duration.
  GridRun on = grid_run(align(34), {});
  CHECK_EQ(on.requests, 3);
  CHECK(on.nominal());
  // A camera one frame slow, asked two frames ahead: on the grid again.
  GridRun slow = grid_run(align(67), [](Camera& k) { k.delay = 1; });
  CHECK(slow.nominal());
  // One frame and 5 ms late (38 ms: capture jitter): within 1.5 frames -> still nominal.
  GridRun jitter = grid_run(align(34), [](Camera& k) { k.delay = 1, k.late_us = 5000; });
  CHECK(jitter.nominal());
  // A camera two frames late (67 ms, more than 1.5 frames): honestly a timeline.
  GridRun late = grid_run(align(34), [](Camera& k) { k.delay = 2; });
  CHECK(!late.mpd.empty() && !late.nominal());
  // A stray keyframe two frames before every second (a viewer's request). The segmenter's default
  // window (a twentieth: 100 ms) lets it cut the segment early -> timeline; a window of 1.5 frames
  // keeps the asked-for keyframe -> nominal.
  GridRun stray = grid_run(align(34), [](Camera& k) { k.stray = 28; });
  CHECK(!stray.mpd.empty() && !stray.nominal());
  GridRun narrow = grid_run(align(34, 50), [](Camera& k) { k.stray = 28; });
  CHECK(narrow.nominal());
  // A 4 s clip extended just before its end (another trigger): the 4 s grid point, skipped while
  // the clip was to end there, is asked for then -> still nominal.
  GridRun ext = grid_run(align(34), {}, 4000, 120);  // after frame 119: the 4 s point was skipped
  CHECK_EQ(ext.requests, 3);
  CHECK(ext.nominal());
  // The lead is capped at a twentieth of the interval: 500 ms segments, a lead of 200 ms asked for,
  // 25 ms used — the keyframe comes one frame after the grid point, not 167 ms before it (outside
  // the segmenter's 25 ms window, where it would not count).
  GridRun cap = grid_run(
      [](RecorderConfig& c) {
        c.keyframe_every_ms = 500;
        c.keyframe_lead_ms = 200;
      },
      {}, 6000, 0, 500);
  CHECK(cap.nominal());
}

// C1.25c: a nominal MPD checks where the last segment ends too — a last segment that runs over two
// places (its keyframe never came) would otherwise be hidden by the count of ceil(total / duration).
TEST(recorder_clip_last_segment_over_two_places_keeps_a_timeline) {
  GridRun two = grid_run({}, [](Camera& k) { k.gop = 1000; }, 4000);  // one keyframe: one 4 s segment
  CHECK(!two.mpd.empty() && !two.nominal());
  CHECK(two.mpd.find("<S t=\"0\" d=\"360000\"/>") != std::string::npos);
}

TEST(recorder_clip_ends_on_request_is_cancelled_or_ended_by_the_clock) {
  // end_clip() before the keyframe came: cancelled. After: ended.
  {
    ClipRig r;
    r.camera.obey = false;
    r.camera.frame_no = 1;  // no keyframe soon
    r.rec->begin_clip(Recorder::kNoEnd);
    r.run();
    r.rec->end_clip();
    r.run();
    CHECK_EQ(r.ended(), "cancelled before its keyframe came");
    r.camera.obey = true;
    r.rec->begin_clip(Recorder::kNoEnd);
    r.run();
    r.camera.push(20);
    r.run();
    r.rec->end_clip();
    r.run(20);
    CHECK_EQ(r.ended(1), "ended");
    CHECK_EQ(r.rec->stats().frames, uint64_t(20));
  }
  // The camera stops sending mid-clip: the clock ends it (its length + the grace).
  {
    ClipRig r([](RecorderConfig& c) { c.clip_grace_ms = 50; });
    r.rec->begin_clip(300);
    r.run();
    r.camera.push(3);
    r.run(500);
    CHECK_EQ(r.ended(), "no frames came: ended by the clock");
  }
}

// The segments a static MPD names, or -1 (not one, or not static).
int static_mpd_segments(const Bytes& text) {
  auto m = dash::parse_mpd(std::string_view(reinterpret_cast<const char*>(text.data()), text.size()));
  if (!m || m->dynamic || m->periods.empty() || m->periods[0].sets.empty() || m->periods[0].sets[0].representations.empty())
    return -1;
  auto list = dash::list_segments(m->periods[0].sets[0].representations[0], m->duration);
  return list ? int(list->size()) : -1;
}

// C1.23b: abort_clip() — Matter's Inactive: no last segment, the one being made is cancelled, the
// closing manifest names what arrived; armed afterwards, the next clip records. Generic, and Matter
// (whose next clip takes the next session number).
TEST(recorder_abort_stops_now_and_the_next_clip_records) {
  for (bool matter : {false, true}) {
    std::vector<uint64_t> next;
    ClipRig r([&](RecorderConfig& c) {
      c.ingest.interface = ingest::Interface::dash;
      if (!matter) return;
      matter_push_av::TransportConfig m;
      m.options.interface = matter_push_av::CmafInterface::interface2_dash;
      m.options.segment_duration_ms = 1000;
      c.producer = matter_push_av::producer_factory(m, [&](uint64_t n) { next.push_back(n); });
    });
    r.camera.gop = 30;
    r.rec->begin_clip(Recorder::kNoEnd);
    r.run();
    r.camera.push(75);  // 2.5 s: segments 1 and 2 complete, the third being made
    r.run(100);
    r.rec->abort_clip();
    r.run(100);
    const std::string why = r.ended();
    CHECK(why.rfind("aborted: 2 segments kept, ", 0) == 0);
    CHECK_EQ(r.camera.push(10), 0);  // nothing is taken after it
    const std::string mpd = matter ? "session_1/index.mpd" : "clip_1/manifest.mpd";
    CHECK_EQ(static_mpd_segments(r.server.server.store[mpd]), 2);
    const std::string third = matter ? "session_1/video/segment_1003.m4s" : "clip_1/video/segment-3.cmfv";
    CHECK(r.server.server.store.count(third) == 0);  // cancelled, never stored
    // Armed: a new clip records.
    CHECK(r.rec->begin_clip(500));
    r.run();
    r.camera.push(30);
    r.run(100);
    r.rec->stop(3000);
    run_until(r.loop, [&] { return r.log.has(EventType::stopped); }, 3000);
    CHECK(!r.log.has(EventType::failed));
    CHECK_EQ(r.rec->stats().clips, uint64_t(2));
    CHECK(r.server.server.store.count(matter ? "session_2/video/segment_1001.m4s" : "clip_2/video/segment-1.cmfv") == 1);
    if (matter) CHECK(next == std::vector<uint64_t>({2, 3}));  // the aborted session's number stays used
  }
}

// C1.24a, found on the P4: one frame stamped >80 ms late (the camera stamps at dequeue) made the
// session fill a "gap" and drop real frames until the next keyframe — ~4 s frozen, though no frame
// was missing. With the source's frame counter, late is not lost.
TEST(recorder_a_late_frame_is_not_a_gap_a_missing_one_is) {
  for (bool missing : {false, true}) {
    EventLoop loop;
    SocketServer s(loop);
    Log log;
    RecorderConfig c;
    c.url = s.url();
    c.loop = &loop;
    c.ingest.segments.segment_ms = 1000;
    Recorder rec(c, [&](const Event& e) { log.events.push_back(e); });
    VideoTrack t;
    t.fps_milli = 25000;
    t.bitrate = 2000000;
    rec.add_video_track(t);
    rec.start();
    int64_t index = 0;
    for (int i = 0; i < 50; i++, index++) {
      int64_t at = int64_t(i) * 40000;
      if (i >= 20) at += 50000;      // frame 20 stamped 50 ms late (90 ms after frame 19) ...
      if (missing && i == 20) index += 3;  // ... or: three frames really missing before it
      const Bytes f = frame(i % 25 == 0);
      rec.push_frame(0, f.data(), f.size(), at, i % 25 == 0, index);
      if (i % 10 == 0) run_until(loop, [] { return false; }, 5);
    }
    rec.stop(3000);
    run_until(loop, [&] { return log.has(EventType::stopped); }, 3000);
    bool gap = false;
    for (const Event& e : log.events) gap = gap || (e.type == EventType::problem && e.text.find("gap") != std::string::npos);
    CHECK_EQ(gap, missing);                                    // filler only for a real hole
    CHECK_EQ(rec.stats().late_frames, uint64_t(missing ? 0 : 1));
    CHECK_EQ(rec.stats().frames, uint64_t(50));
  }
}

// ---------------------------------------------------------------------------
// C1.25a: recorders driven from a control side (recorder_control.h)
// ---------------------------------------------------------------------------

TEST(recorder_clip_events_carry_the_tag_of_their_begin_clip) {
  ClipRig r;
  r.rec->begin_clip(500, 7);
  r.run();
  r.camera.push(30);
  r.run(20);
  // The next clip is begun while nothing of the first one's end has been looked at.
  r.rec->begin_clip(Recorder::kNoEnd, 8);
  r.rec->end_clip();  // cancelled before its keyframe: still tag 8
  r.rec->begin_clip(500, 9);
  r.run();
  r.camera.push(30);
  r.run(20);
  std::string seen;
  for (const Event& e : r.log.events)
    if (e.type == EventType::clip_started || e.type == EventType::clip_ended)
      seen += std::string(e.type == EventType::clip_started ? "s" : "e") + std::to_string(e.tag) + " ";
  CHECK_EQ(seen, "s7 e7 e8 s9 e9 ");
}

TEST(recorders_on_one_thread_are_driven_by_calls_and_answer_with_events) {
  // The server on its own thread; two recordings on the recorders' one thread; frames from here.
  // (The test server takes one connection: each recording has its own connection, so two servers.)
  EventLoop server_loop;
  SocketServer s(server_loop), s2(server_loop);
  std::thread server_thread = platform::start_thread("test_server", 16384, 5, [&] { server_loop.run(); });
  std::mutex m;
  std::map<RecorderControl::Id, std::string> seen;  // per recording: s<tag> e<tag> ...
  std::atomic<int> keyframes_asked{0}, ended{0}, failed{0};
  {
    LocalRecorders::Options o;
    o.on_keyframe_needed = [&] { keyframes_asked++; };
    LocalRecorders recorders(o);
    RecorderControl& control = recorders;  // what a controller sees
    auto on_event = [&](RecorderControl::Id id, const Event& e) {
      std::lock_guard<std::mutex> lock(m);
      if (e.type == EventType::clip_started) seen[id] += "s" + std::to_string(e.tag) + " ";
      if (e.type == EventType::clip_ended) seen[id] += "e" + std::to_string(e.tag) + " ", ended++;
      if (e.type == EventType::failed) failed++;
    };
    auto recording = [&](const char* folder, bool matter) {
      RecorderControl::Recording r;
      r.config.url = matter ? s2.url() : s.url();
      if (matter) {
        matter_push_av::TransportConfig mc;
        mc.options.segment_duration_ms = 1000;
        mc.split_by_time = false;
        // The controller numbers the sessions: 41 for the clip tagged 1, 42 for the next.
        auto n = std::make_shared<uint64_t>(40);
        r.config.producer = matter_push_av::producer_factory(mc, {}, [n] { return ++*n; });
      } else {
        r.config.ingest.interface = ingest::Interface::cmaf;
        r.config.ingest.segments.segment_ms = 1000;
      }
      VideoTrack t;
      t.name = folder;
      t.fps_milli = 30000;
      t.bitrate = 2000000;
      r.tracks.push_back(t);
      return r;
    };
    const RecorderControl::Id a = control.open(recording("cam", false), on_event);
    const RecorderControl::Id b = control.open(recording("video", true), on_event);
    CHECK(a != 0 && b != 0 && a != b);
    auto push = [&](int frames, int64_t from) {
      for (int i = 0; i < frames; i++) {
        const Bytes f = frame(i == 0);
        recorders.push_frame(a, 0, f.data(), f.size(), (from + i) * 33333, i == 0);
        recorders.push_frame(b, 0, f.data(), f.size(), (from + i) * 33333, i == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    };
    auto wait = [&](int n) {
      for (int i = 0; i < 400 && ended < n; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      return ended >= n;
    };
    // Only b records the first clip; a takes nothing (no clip: no copy).
    control.begin_clip(b, 1000, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));  // the calls are posted: let them land
    push(45, 0);
    CHECK(wait(1));
    CHECK_EQ(recorders.stats(a).frames, uint64_t(0));
    CHECK_EQ(recorders.stats(b).frames, uint64_t(31));  // 1 s (frames 0-30 at 33.333 ms), then ended by its length
    // Both record the second; b is stopped at once (Matter's Inactive), a ends on request.
    control.begin_clip(a, Recorder::kNoEnd, 5);
    control.begin_clip(b, Recorder::kNoEnd, 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    push(40, 100);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the first uploads are answered
    control.abort_clip(b);
    control.end_clip(a);
    CHECK(wait(3));
    CHECK(keyframes_asked >= 3);
    // Closed: no event after close() returns; the recorders finish in the background and go.
    control.close(a, 3000);
    control.close(b, 3000);
    const int after_close = ended;
    control.begin_clip(a, 1000, 99);  // too late: ignored
    for (int i = 0; i < 400 && recorders.count() > 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK_EQ(recorders.count(), size_t(0));
    CHECK_EQ(int(ended), after_close);
    // A recording that cannot work answers with `failed`, and close() still clears it.
    RecorderControl::Recording bad = recording("x", false);
    bad.config.url = "ftp://nowhere/";
    const RecorderControl::Id c = control.open(std::move(bad), on_event);
    for (int i = 0; i < 400 && failed == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK_EQ(int(failed), 1);
    control.close(c, 0);
    for (int i = 0; i < 400 && recorders.count() > 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK_EQ(recorders.count(), size_t(0));
  }
  server_loop.post([&] { server_loop.stop(); });
  server_thread.join();
  std::lock_guard<std::mutex> lock(m);
  CHECK_EQ(seen.size(), size_t(2));
  CHECK_EQ(seen.begin()->second, "s5 e5 ");
  CHECK_EQ(seen.rbegin()->second, "s1 e1 s2 e2 ");
  // The generic recording under its own names, Matter's under the sessions the controller gave.
  CHECK(s.server.store.count("cam/segment-1.cmfv") == 1);  // ended on request: its one segment (one keyframe)
  CHECK(s2.server.store.count("session_41/video/segment_1001.m4s") == 1);
  CHECK(s2.server.store.count("session_42/video/video.init") == 1);
  CHECK(s2.server.store.count("session_43/video/video.init") == 0);
}

TEST(recorder_on_a_shared_loop_can_be_destroyed_when_it_failed_while_stopping) {
  // Found on the P4 (C1.25, LocalRecorders): stop() waits for the last uploads with a 20 ms check
  // timer; when the recording FAILED meanwhile (here: the closing manifest refused, 404), the
  // recorder said `stopped` — and its owner destroyed it, with that timer still on the loop.
  EventLoop loop;
  SocketServer s(loop);
  s.server.answer_first["manifest.mpd"] = {200, 404};  // the first MPD goes in, the closing one is refused
  Log log;
  RecorderConfig c;
  c.url = s.url();
  c.loop = &loop;
  c.ingest.interface = ingest::Interface::dash;
  c.ingest.segments.segment_ms = 1000;
  std::unique_ptr<Recorder> rec;
  rec = std::make_unique<Recorder>(c, [&](const Event& e) {
    log.events.push_back(e);
    if (e.type == EventType::stopped) loop.post([&] { rec.reset(); });  // as LocalRecorders does
  });
  VideoTrack t;
  t.fps_milli = 30000;
  t.bitrate = 2000000;
  rec->add_video_track(t);
  rec->start();
  for (int i = 0; i < 45; i++) {
    const Bytes f = frame(i % 30 == 0);
    rec->push_frame(0, f.data(), f.size(), int64_t(i) * 33333, i % 30 == 0);
  }
  run_until(loop, [] { return false; }, 300);
  rec->stop(3000);
  CHECK(run_until(loop, [&] { return !rec; }, 3000));
  run_until(loop, [] { return false; }, 200);  // the check timer would fire here (ASan: use after free)
  CHECK(log.has(EventType::failed));
  CHECK(log.has(EventType::stopped));
}
