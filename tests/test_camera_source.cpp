// Step 37 — CameraSource with a fake camera: the frame bus starts and stops
// it, frames arrive in order with the camera's capture times, a keyframe
// request reaches the encoder, and a loop that falls behind costs pictures,
// never encoded frames.

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "core/loop.h"
#include "h264/access_unit.h"
#include "media/camera_source.h"
#include "media/frame_bus.h"
#include "platform/platform.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::media;

namespace {

void run_until(EventLoop& loop, std::function<bool()> done, int64_t max_ms) {
  EventLoop::TimerId tick = 0;
  std::function<void()> check = [&] {
    if (done()) return loop.stop();
    tick = loop.add_timer(2, check);
  };
  tick = loop.add_timer(2, check);
  EventLoop::TimerId fail_safe = loop.add_timer(max_ms, [&] { loop.stop(); });
  loop.run();
  loop.cancel_timer(tick);
  loop.cancel_timer(fail_safe);
}

// Plays the frames of a real H.264 clip at a fixed rate, like a camera with
// a hardware encoder: a keyframe after start() and after force_keyframe().
class FakeCamera : public Camera {
 public:
  explicit FakeCamera(int64_t period_us) : period_us_(period_us) {
    std::string s = test_data("h264_baseline_320x180.h264");
    Bytes clip(s.begin(), s.end());
    h264::Stream st = h264::analyze(clip.data(), clip.size());
    for (const h264::AccessUnit& au : st.units)
      if (au.has_picture()) frames_.push_back({Bytes(clip.begin() + long(au.offset), clip.begin() + long(au.offset + au.size)), au.idr});
  }
  bool start() override {
    std::lock_guard<std::mutex> g(m_);
    streaming_ = true;
    starts_++;
    next_ = 0;  // a new stream: frame 0 is the clip's IDR
    next_us_ = platform::now_us();
    return true;
  }
  void stop() override {
    std::lock_guard<std::mutex> g(m_);
    streaming_ = false;
    stops_++;
  }
  bool next_frame(CameraFrame& out, bool encode) override {
    // Wait for the frame time, like DQBUF.
    int64_t wait = next_us_ - platform::now_us();
    if (wait > 0) std::this_thread::sleep_for(std::chrono::microseconds(wait));
    std::lock_guard<std::mutex> g(m_);
    if (!streaming_) return false;
    next_us_ += period_us_;
    out.capture_us = platform::now_us();
    if (!encode) {
      unencoded_++;
      return true;
    }
    bool idr = force_.exchange(false);
    // A forced keyframe: jump to the clip's next IDR (the real encoder makes one).
    if (idr)
      while (!frames_[next_ % frames_.size()].second) next_++;
    const auto& f = frames_[next_++ % frames_.size()];
    out.annex_b = f.first;
    out.keyframe = f.second;
    encoded_++;
    return true;
  }
  void force_keyframe() override { force_ = true, forced_++; }
  void set_bitrate(uint32_t bps) override { bitrate_ = bps; }

  std::atomic<int> starts_{0}, stops_{0}, encoded_{0}, unencoded_{0}, forced_{0};
  std::atomic<uint32_t> bitrate_{0};

 private:
  int64_t period_us_;
  std::vector<std::pair<Bytes, bool>> frames_;
  std::mutex m_;
  bool streaming_ = false;
  size_t next_ = 0;
  int64_t next_us_ = 0;
  std::atomic<bool> force_{false};
};

struct Collect : FrameSink {
  std::vector<FramePtr> frames;
  std::function<void()> on_each;
  void on_frame(const FramePtr& f) override {
    frames.push_back(f);
    if (on_each) on_each();
  }
};

}  // namespace

TEST(camera_source_runs_while_the_bus_has_sinks) {
  EventLoop loop;
  FakeCamera cam(10'000);  // 100 frames/s
  CameraSource src(loop, cam);
  FrameBus bus(&src);
  Collect sink;
  CHECK(!src.running());
  bus.attach(&sink);  // the first sink starts the camera
  CHECK(src.running());
  CHECK_EQ(int(cam.starts_), 1);
  run_until(loop, [&] { return sink.frames.size() >= 20; }, 3000);
  CHECK(sink.frames.size() >= 20);
  if (sink.frames.size() < 20) return;
  CHECK(sink.frames[0]->keyframe);  // a new stream starts with one
  bool in_order = true, stamped = true;
  for (size_t i = 1; i < sink.frames.size(); i++) {
    in_order = in_order && sink.frames[i]->index == sink.frames[i - 1]->index + 1;
    stamped = stamped && sink.frames[i]->capture_us > sink.frames[i - 1]->capture_us;
  }
  CHECK(in_order);
  CHECK(stamped);  // the camera's capture times, rising
  int64_t span = sink.frames.back()->capture_us - sink.frames.front()->capture_us;
  CHECK(span >= 15 * 10'000);  // ~10 ms apart (19 gaps), never bunched
  bus.detach(&sink);           // the last sink stops it
  CHECK(!src.running());
  CHECK_EQ(int(cam.stops_), 1);
  size_t n = sink.frames.size();
  run_until(loop, [] { return false; }, 50);
  CHECK_EQ(sink.frames.size(), n);  // nothing after stop, even frames already posted
}

TEST(camera_source_passes_keyframe_requests_and_bitrate_to_the_camera) {
  EventLoop loop;
  FakeCamera cam(10'000);
  CameraSource src(loop, cam);
  FrameBus bus(&src);
  Collect sink;
  bus.attach(&sink);
  run_until(loop, [&] { return sink.frames.size() >= 5; }, 2000);
  size_t before = sink.frames.size();
  bus.request_keyframe();  // what a PLI does (Step 33)
  run_until(loop, [&] { return sink.frames.size() >= before + 4; }, 2000);
  CHECK_EQ(int(cam.forced_), 1);
  CHECK_EQ(src.keyframe_requests(), uint32_t(1));
  bool keyframe_after = false;
  for (size_t i = before; i < sink.frames.size() && i < before + 3; i++) keyframe_after = keyframe_after || sink.frames[i]->keyframe;
  CHECK(keyframe_after);  // within a frame or two of the request
  src.set_bitrate(1'500'000);
  CHECK_EQ(uint32_t(cam.bitrate_), uint32_t(1'500'000));
  bus.detach(&sink);
}

TEST(camera_source_drops_pictures_not_frames_when_the_loop_is_behind) {
  EventLoop loop;
  FakeCamera cam(2'000);  // 500 frames/s
  CameraSource::Options o;
  o.max_in_flight = 2;
  CameraSource src(loop, cam, o);
  FrameBus bus(&src);
  Collect sink;
  // A sink that takes 15 ms per frame: the loop cannot keep up.
  sink.on_each = [] { std::this_thread::sleep_for(std::chrono::milliseconds(15)); };
  bus.attach(&sink);
  run_until(loop, [&] { return sink.frames.size() >= 10; }, 3000);
  bus.detach(&sink);
  CHECK(sink.frames.size() >= 10);
  CHECK(src.pictures_dropped() > 0);       // pictures given back unencoded ...
  CHECK(int(cam.unencoded_) > 0);
  CHECK_EQ(int(cam.encoded_), int(src.frames_posted()));  // ... and every ENCODED frame was sent on
  // The frames that arrived are consecutive frames of the encoder's stream.
  bool consecutive = true;
  for (size_t i = 1; i < sink.frames.size(); i++) consecutive = consecutive && sink.frames[i]->index == sink.frames[i - 1]->index + 1;
  CHECK(consecutive);
}
