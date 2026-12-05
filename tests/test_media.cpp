// Step 30a — the media plumbing: EventLoop::post() from other threads, frames,
// the frame bus, the file source and the encoder source (its own thread).
//
// Threads make tests flaky when they depend on timing, so these tests check
// ORDER and COUNTS, and use time only with wide margins. Every test that runs
// a loop also arms a fail-safe timer that stops it.

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "core/loop.h"
#include "h264/access_unit.h"
#include "h264/pcm_encoder.h"
#include "media/encoder_source.h"
#include "media/file_source.h"
#include "media/frame.h"
#include "media/frame_bus.h"
#include "platform/platform.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::media;

namespace {

// Which thread are we on? Not std::this_thread::get_id(): on ESP-IDF it
// aborts in a task that is not a pthread, such as app_main, where the tests
// (and so the loops) run. A thread_local flag works in any thread or task:
// each test sets it on its own thread; other threads see their own copy, false.
thread_local bool t_test_thread = false;

Bytes file(const char* name) {
  std::string s = test_data(name);
  return Bytes(s.begin(), s.end());
}

// Collects frames; optionally stops the loop after `stop_after` frames.
struct Collector : FrameSink {
  EventLoop* loop = nullptr;
  size_t stop_after = 0;
  std::vector<FramePtr> frames;
  bool on_test_thread = true;  // false if any frame arrived on another thread
  void on_frame(const FramePtr& f) override {
    frames.push_back(f);
    on_test_thread = on_test_thread && t_test_thread;
    if (loop && stop_after && frames.size() == stop_after) loop->stop();
  }
  Bytes joined() const {
    Bytes all;
    for (const FramePtr& f : frames) all.insert(all.end(), f->data.begin(), f->data.end());
    return all;
  }
};

// A source that only records what the bus asks of it.
struct FakeSource : MediaSource {
  bool on = false;
  int starts = 0, stops = 0, keyframe_requests = 0;
  bool start(FrameBus&) override { return on = true, ++starts; }
  void stop() override { on = false, ++stops; }
  bool running() const override { return on; }
  void request_keyframe() override { keyframe_requests++; }
};

// A still grey picture for the encoder source.
struct GreyPicture {
  std::vector<uint8_t> y, uv;
  h264::Picture pic;
  GreyPicture(int w, int h) : y(size_t(w * h), 0x80), uv(size_t(w / 2 * h / 2), 0x80) {
    pic = h264::Picture{w, h, y.data(), uv.data(), uv.data(), w, w / 2};
  }
};

}  // namespace

TEST(loop_post_runs_callbacks_in_order_on_the_loop_thread) {
  EventLoop loop;
  std::vector<int> seen;
  bool ran_on_loop_thread = false;
  t_test_thread = true;  // this thread runs the loop
  loop.add_timer(5000, [&] { loop.stop(); });  // fail-safe

  // Another thread posts 200 callbacks, the last one stops the loop. The loop
  // is asleep in poll() with nothing else to do: only post() can wake it.
  std::thread t = platform::start_thread("poster", 4096, 5, [&] {
    for (int i = 0; i < 200; i++) loop.post([&seen, i] { seen.push_back(i); });
    loop.post([&] {
      ran_on_loop_thread = t_test_thread;
      loop.stop();
    });
  });
  loop.run();
  t.join();
  CHECK_EQ(seen.size(), size_t(200));
  bool in_order = true;
  for (size_t i = 0; i < seen.size(); i++) in_order = in_order && seen[i] == int(i);
  CHECK(in_order);
  CHECK(ran_on_loop_thread);
  CHECK_EQ(loop.posted_run(), uint64_t(201));
}

TEST(loop_post_from_many_threads_loses_nothing) {
  EventLoop loop;
  int count = 0;  // touched only by posted callbacks: on the loop thread, no lock needed
  constexpr int kThreads = 4, kEach = 250;
  std::atomic<int> finished{0};
  loop.add_timer(5000, [&] { loop.stop(); });
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; t++)
    threads.push_back(platform::start_thread("poster", 4096, 5, [&] {
      for (int i = 0; i < kEach; i++) loop.post([&] { count++; });
      if (++finished == kThreads) loop.post([&] { loop.stop(); });  // after this thread's own posts
    }));
  loop.run();
  for (std::thread& t : threads) t.join();
  // The stop callback was posted after the last thread's posts, but other
  // threads' posts may still have come after it: run what is left.
  loop.post([&] { loop.stop(); });
  loop.run();
  CHECK_EQ(count, kThreads * kEach);
}

TEST(loop_post_wakes_a_loop_already_asleep_in_poll) {
  // Nothing is posted before run(): the first post() comes from another
  // thread while the loop already sleeps in poll(). (The first version of
  // post() created its wake socket right then — too late for a poll() that
  // was not watching it; the loop slept on until its next timer.)
  EventLoop loop;
  int64_t posted_at = 0, ran_at = 0;
  loop.add_timer(5000, [&] { loop.stop(); });  // fail-safe; without a wake-up we would sleep until here
  std::thread t = platform::start_thread("poster", 4096, 5, [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the loop is in poll() by now
    posted_at = platform::now_ms();
    loop.post([&] {
      ran_at = platform::now_ms();
      loop.stop();
    });
  });
  loop.run();
  t.join();
  CHECK(ran_at > 0);
  CHECK(ran_at - posted_at < 500);  // typically well under 1 ms
}

TEST(loop_post_before_run_runs_when_the_loop_starts) {
  EventLoop loop;
  std::vector<int> order;
  loop.post([&] { order.push_back(1); });
  loop.post([&] { order.push_back(2); });
  loop.add_timer(0, [&] {
    order.push_back(3);  // posted work runs before the first timers
    loop.stop();
  });
  loop.run();
  CHECK(order == std::vector<int>({1, 2, 3}));
}

TEST(media_frame_from_our_encoder) {
  h264::EncoderConfig cfg;
  cfg.width = 32;
  cfg.height = 32;
  h264::PcmEncoder enc(cfg);
  GreyPicture g(32, 32);
  FramePtr key = make_h264_frame(enc.encode(g.pic), 1000, 0);
  FramePtr next = make_h264_frame(enc.encode(g.pic), 34333, 1);
  CHECK(key->keyframe);
  CHECK(!next->keyframe);
  CHECK_EQ(key->nals.size(), size_t(3));  // SPS PPS IDR
  CHECK_EQ(int(key->nals[0].type), 7);
  CHECK_EQ(int(key->nals[1].type), 8);
  CHECK_EQ(int(key->nals[2].type), 5);
  CHECK(key->find_nal(5) == &key->nals[2]);
  CHECK(next->find_nal(5) == nullptr);
  // Each range points at its NAL header byte, right after a start code.
  for (const NalRange& n : key->nals) {
    CHECK(n.offset >= 3 && n.offset + n.size <= key->data.size());
    CHECK_EQ(int(key->data[n.offset] & 0x1f), int(n.type));
    CHECK_EQ(int(key->data[n.offset - 1]), 1);
  }
  CHECK_EQ(key->capture_us, int64_t(1000));
  CHECK_EQ(next->index, uint32_t(1));
}

TEST(media_bus_starts_the_source_for_the_first_sink_and_stops_it_after_the_last) {
  FakeSource src;
  FrameBus bus(&src);
  Collector a, b;
  CHECK(!src.on);
  bus.attach(&a);
  CHECK(src.on);
  CHECK_EQ(src.starts, 1);
  bus.attach(&b);
  bus.attach(&b);  // twice: ignored
  CHECK_EQ(bus.sink_count(), size_t(2));
  CHECK_EQ(src.starts, 1);

  // Both sinks get the SAME frame, not a copy.
  FramePtr f = make_h264_frame(Bytes{0, 0, 0, 1, 0x65, 0x88}, 0, 0);
  bus.publish(f);
  CHECK_EQ(a.frames.size(), size_t(1));
  CHECK(a.frames[0].get() == b.frames[0].get());
  CHECK_EQ(f.use_count(), 3L);  // ours + one per sink

  bus.request_keyframe();
  CHECK_EQ(src.keyframe_requests, 1);
  bus.detach(&a);
  CHECK(src.on);  // b still watches
  bus.detach(&b);
  CHECK(!src.on);
  CHECK_EQ(src.stops, 1);
  bus.request_keyframe();  // nobody running: not forwarded
  CHECK_EQ(src.keyframe_requests, 1);
}

TEST(media_bus_a_sink_may_detach_itself_or_another_while_handling_a_frame) {
  FrameBus bus;
  Collector later;
  struct Leaver : FrameSink {
    FrameBus* bus;
    FrameSink* other;
    int got = 0;
    void on_frame(const FramePtr&) override {
      got++;
      bus->detach(this);
      bus->detach(other);  // removed before its turn: must not be called
    }
  } leaver;
  leaver.bus = &bus;
  leaver.other = &later;
  bus.attach(&leaver);
  bus.attach(&later);
  bus.publish(make_h264_frame(Bytes{0, 0, 1, 0x41, 0x9a}, 0, 0));
  CHECK_EQ(leaver.got, 1);
  CHECK_EQ(later.frames.size(), size_t(0));
  CHECK_EQ(bus.sink_count(), size_t(0));
  bus.publish(make_h264_frame(Bytes{0, 0, 1, 0x41, 0x9a}, 0, 1));
  CHECK_EQ(leaver.got, 1);
}

TEST(media_file_source_plays_every_frame_in_order) {
  // x264, 320x180, 30 frames, IDR every 10. Played 10x faster than real time.
  Bytes data = file("h264_baseline_320x180.h264");
  EventLoop loop;
  FileSource src(loop, data, 300, /*repeat=*/false);
  CHECK(src.ok());
  CHECK_EQ(src.frame_count(), size_t(30));
  FrameBus bus(&src);
  Collector c;
  c.loop = &loop;
  c.stop_after = 30;
  loop.add_timer(5000, [&] { loop.stop(); });
  int64_t t0 = platform::now_ms();
  bus.attach(&c);  // starts the source: frame 0 right away
  loop.run();
  int64_t took = platform::now_ms() - t0;

  CHECK_EQ(c.frames.size(), size_t(30));
  if (c.frames.size() < 30) return;  // the checks below index the frames
  // Every byte of the file, in order: the frames together ARE the file.
  CHECK(c.joined() == data);
  CHECK(c.frames[0]->keyframe && c.frames[10]->keyframe && c.frames[20]->keyframe);
  CHECK(!c.frames[1]->keyframe);
  CHECK(c.frames[0]->find_nal(7) != nullptr);  // the keyframe carries its SPS
  bool increasing = true;
  for (size_t i = 1; i < c.frames.size(); i++) {
    increasing = increasing && c.frames[i]->capture_us > c.frames[i - 1]->capture_us;
    increasing = increasing && c.frames[i]->index == i;
  }
  CHECK(increasing);
  // 29 periods of 3.3 ms after the first frame: ~97 ms, never faster.
  CHECK(took >= 90 && took < 2000);
  bus.detach(&c);
  CHECK(!src.running());
}

TEST(media_file_source_repeats_and_skips_to_a_keyframe_on_request) {
  EventLoop loop;
  FileSource src(loop, file("h264_baseline_320x180.h264"), 1000, /*repeat=*/true);
  FrameBus bus(&src);
  struct Requester : Collector {
    FrameBus* bus;
    void on_frame(const FramePtr& f) override {
      Collector::on_frame(f);
      if (frames.size() == 3) bus->request_keyframe();  // after file frame 2
    }
  } c;
  c.bus = &bus;
  c.loop = &loop;
  c.stop_after = 40;
  loop.add_timer(5000, [&] { loop.stop(); });
  bus.attach(&c);
  loop.run();
  bus.detach(&c);
  CHECK_EQ(c.frames.size(), size_t(40));
  if (c.frames.size() < 40) return;  // the checks below index the frames
  // Frames 0 1 2, then a jump to file frame 10 (the next IDR): 7 skipped.
  CHECK(c.frames[3]->keyframe);
  CHECK_EQ(src.frames_skipped(), uint32_t(7));
  // Then on through the file and round again: 3 + 20 frames later, frame 0 again.
  CHECK(c.frames[23]->keyframe);
  CHECK(c.frames[23]->data.size() == c.frames[0]->data.size());
}

TEST(media_encoder_source_runs_in_its_own_thread) {
  EventLoop loop;
  EncoderSource::Options o;
  o.encoder.width = 64;
  o.encoder.height = 48;
  o.encoder.fps_num = 100;  // 10 ms per frame
  o.encoder.keyframe_interval = 1000;
  GreyPicture g(64, 48);
  std::atomic<int> provider_calls{0};
  std::atomic<bool> provider_on_test_thread{false};
  t_test_thread = true;
  EncoderSource src(loop, o, [&](uint32_t) -> const h264::Picture& {
    provider_calls++;
    if (t_test_thread) provider_on_test_thread = true;
    return g.pic;
  });
  CHECK(src.ok());
  FrameBus bus(&src);
  struct Requester : Collector {
    FrameBus* bus;
    void on_frame(const FramePtr& f) override {
      Collector::on_frame(f);
      if (frames.size() == 5) bus->request_keyframe();
    }
  } c;
  c.bus = &bus;
  c.loop = &loop;
  c.stop_after = 20;
  loop.add_timer(5000, [&] { loop.stop(); });
  bus.attach(&c);
  CHECK(src.running());
  loop.run();
  bus.detach(&c);  // stops and joins the thread
  CHECK(!src.running());

  CHECK_EQ(c.frames.size(), size_t(20));
  if (c.frames.size() < 20) return;  // the checks below index the frames
  CHECK(c.on_test_thread);            // sinks run on the loop thread (this one)
  CHECK(!provider_on_test_thread);    // pictures are taken on the encoder thread
  CHECK(c.frames[0]->keyframe);
  // The request after frame 4 reaches the encoder thread within a frame or
  // two (it may already be encoding the next one).
  int requested_key = -1;
  for (size_t i = 5; i < c.frames.size() && requested_key < 0; i++)
    if (c.frames[i]->keyframe) requested_key = int(i);
  CHECK(requested_key >= 5 && requested_key <= 8);
  // Capture times ~10 ms apart (wide margin: the scheduler is not exact).
  int64_t span = c.frames[19]->capture_us - c.frames[0]->capture_us;
  CHECK(span > 19 * 10000 * 8 / 10 && span < 19 * 10000 * 3);
  // The frames together are a valid stream.
  Bytes all = c.joined();
  h264::Stream s = h264::analyze(all.data(), all.size());
  CHECK(s.errors.empty());
  CHECK_EQ(src.frames_dropped(), uint32_t(0));
}

TEST(media_encoder_source_drops_pictures_when_the_loop_falls_behind) {
  EventLoop loop;
  EncoderSource::Options o;
  o.encoder.width = 32;
  o.encoder.height = 32;
  o.encoder.fps_num = 100;
  o.encoder.keyframe_interval = 1000;  // no scheduled keyframes after the first
  o.max_in_flight = 1;
  std::vector<GreyPicture> pics;
  for (int i = 0; i < 4; i++) {
    pics.emplace_back(32, 32);
    std::fill(pics.back().y.begin(), pics.back().y.end(), uint8_t(40 + 50 * i));  // changing content
  }
  EncoderSource src(loop, o, [&](uint32_t n) -> const h264::Picture& { return pics[n % 4].pic; });
  FrameBus bus(&src);
  // A badly behaved sink: blocks the loop for 35 ms per frame, ~3.5 frame periods.
  struct Slow : Collector {
    void on_frame(const FramePtr& f) override {
      Collector::on_frame(f);
      std::this_thread::sleep_for(std::chrono::milliseconds(35));
    }
  } c;
  c.loop = &loop;
  c.stop_after = 10;
  loop.add_timer(5000, [&] { loop.stop(); });
  bus.attach(&c);
  loop.run();
  bus.detach(&c);

  CHECK_EQ(c.frames.size(), size_t(10));
  if (c.frames.size() < 10) return;  // the checks below index the frames
  CHECK(src.frames_dropped() > 0);
  // Gaps in the picture numbers show the drops...
  bool gaps = false;
  int keyframes = 0;
  for (size_t i = 1; i < c.frames.size(); i++) {
    if (c.frames[i]->index > c.frames[i - 1]->index + 1) gaps = true;
    if (c.frames[i]->keyframe) keyframes++;
  }
  CHECK(gaps);
  // ...but the pictures were dropped BEFORE encoding: no keyframe was needed,
  // and what arrived is still one valid stream.
  CHECK_EQ(keyframes, 0);
  Bytes all = c.joined();
  h264::Stream s = h264::analyze(all.data(), all.size());
  CHECK(s.errors.empty());
}
