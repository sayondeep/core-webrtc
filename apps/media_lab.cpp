// media_lab — Step 30a: a media source, the frame bus, and sinks that come and go.
//
//   ./build/media_lab                      our encoder (Step 28) in its own thread, 320x180 at 30 fps
//   ./build/media_lab --file clip.h264     an .h264 file instead (played at its frame rate)
//   ./build/media_lab --out seen.h264      also write what viewer B received (then: ffplay seen.h264)
//
// The scene, 6 seconds, everything on one event loop:
//   0.0 s  viewer A attaches           -> first sink: the source starts
//   1.0 s  viewer B attaches           -> joins mid-stream: waits for a keyframe, asks for one
//   2.5 s  a SLOW sink attaches        -> blocks the loop 100 ms per frame (what a sink must never do)
//   3.5 s  the slow sink detaches
//   4.5 s  viewer A detaches
//   5.5 s  viewer B detaches           -> last sink: the source stops
// One line per second: frames on the bus, keyframes, bitrate, the delay from
// capture to the sink, and pictures the encoder had to drop.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include "core/bytes.h"
#include "core/loop.h"
#include "media/encoder_source.h"
#include "media/file_source.h"
#include "media/frame_bus.h"
#include "platform/platform.h"
#include "video/pattern.h"

using namespace wr;
using namespace wr::media;

namespace {

int64_t g_start_us = 0;
double since_start() { return (platform::now_us() - g_start_us) / 1e6; }

// A viewer stand-in: what a WebRTC session will do with frames in Step 30b,
// minus the packets. It cannot decode anything before a keyframe.
struct Viewer : FrameSink {
  const char* name;
  FrameBus& bus;
  FILE* out = nullptr;  // optional: write what this viewer gets
  bool waiting_for_keyframe = true;
  uint32_t last_index = 0;
  bool any = false;
  // Counters for the current second.
  int frames = 0, keyframes = 0, waited = 0, gaps = 0;
  size_t bytes = 0;
  int64_t delay_sum_us = 0, delay_max_us = 0;

  Viewer(const char* n, FrameBus& b) : name(n), bus(b) {}

  void join(bool ask_for_keyframe) {
    std::printf("%5.2f s  %s attaches (%zu sink%s before)\n", since_start(), name, bus.sink_count(),
                bus.sink_count() == 1 ? "" : "s");
    bus.attach(this);
    if (ask_for_keyframe) {
      std::printf("         %s asks for a keyframe\n", name);
      bus.request_keyframe();
    }
  }
  void leave() {
    std::printf("%5.2f s  %s detaches (%zu sink%s left)\n", since_start(), name, bus.sink_count() - 1,
                bus.sink_count() - 1 == 1 ? "" : "s");
    bus.detach(this);
  }

  void on_frame(const FramePtr& f) override {
    int64_t delay = platform::now_us() - f->capture_us;  // capture -> here: thread hand-over + loop
    delay_sum_us += delay;
    if (delay > delay_max_us) delay_max_us = delay;
    if (any && f->index != last_index + 1) gaps++;
    any = true;
    last_index = f->index;
    if (waiting_for_keyframe) {
      if (!f->keyframe) {
        waited++;  // useless to a decoder: it refers to frames we never got
        return;
      }
      waiting_for_keyframe = false;
      std::printf("%5.2f s  %s got its first keyframe (picture %u)\n", since_start(), name, f->index);
    }
    frames++;
    bytes += f->data.size();
    if (f->keyframe) keyframes++;
    if (out) std::fwrite(f->data.data(), 1, f->data.size(), out);
  }
};

// Blocks the loop thread in on_frame: never do this. Shows what it costs.
struct SlowSink : FrameSink {
  void on_frame(const FramePtr&) override { std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
};

}  // namespace

int main(int argc, char** argv) {
  std::string file_path, out_path;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--file" && i + 1 < argc) file_path = argv[++i];
    else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
    else {
      std::printf("usage: media_lab [--file clip.h264] [--out seen.h264]\n");
      return 1;
    }
  }

  EventLoop loop;
  std::unique_ptr<MediaSource> source;
  EncoderSource* encoder = nullptr;
  video::Frame picture;  // the encoder thread's current picture
  h264::Picture pic{};
  if (!file_path.empty()) {
    FILE* f = std::fopen(file_path.c_str(), "rb");
    if (!f) return std::printf("cannot open %s\n", file_path.c_str()), 1;
    Bytes data;
    uint8_t buf[65536];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) data.insert(data.end(), buf, buf + n);
    std::fclose(f);
    auto fs = std::make_unique<FileSource>(loop, std::move(data));
    if (!fs->ok()) return std::printf("%s: %s\n", file_path.c_str(), fs->error().c_str()), 1;
    std::printf("source: %s, %zu frames at %.2f frames/s, looping (runs on the loop's timers)\n", file_path.c_str(),
                fs->frame_count(), fs->fps());
    source = std::move(fs);
  } else {
    EncoderSource::Options o;
    o.encoder.width = 320;
    o.encoder.height = 180;
    o.encoder.keyframe_interval = 60;  // every 2 s
    auto es = std::make_unique<EncoderSource>(loop, o, [&](uint32_t n) -> const h264::Picture& {
      picture = video::test_pattern(320, 180, int(n));  // the camera's "DQBUF"
      pic = h264::Picture{picture.width, picture.height, picture.y.data(), picture.u.data(), picture.v.data(),
                          picture.width, picture.cw()};
      return pic;
    });
    if (!es->ok()) return std::printf("encoder: %s\n", es->error().c_str()), 1;
    std::printf("source: our encoder (Step 28) in its own thread, 320x180, 30 frames/s, keyframe every 2 s\n");
    encoder = es.get();
    source = std::move(es);
  }

  FrameBus bus(source.get());
  Viewer a("viewer A", bus), b("viewer B", bus);
  SlowSink slow;
  if (!out_path.empty() && !(b.out = std::fopen(out_path.c_str(), "wb")))
    return std::printf("cannot write %s\n", out_path.c_str()), 1;

  std::printf("\n");
  g_start_us = platform::now_us();
  a.join(false);
  loop.add_timer(1000, [&] { b.join(true); });
  loop.add_timer(2500, [&] {
    std::printf("%5.2f s  a SLOW sink attaches: 100 ms of work per frame, on the loop thread\n", since_start());
    bus.attach(&slow);
  });
  loop.add_timer(3500, [&] {
    std::printf("%5.2f s  the slow sink detaches\n", since_start());
    bus.detach(&slow);
  });
  loop.add_timer(4500, [&] { a.leave(); });
  loop.add_timer(5500, [&] {
    b.leave();
    std::printf("         source %s\n", source->running() ? "still running" : "stopped: nobody watches");
  });
  loop.add_timer(6000, [&] { loop.stop(); });

  // Once a second: what each viewer got in that second.
  uint64_t last_published = 0;
  uint32_t last_dropped = 0;
  std::function<void()> report = [&] {
    uint64_t pub = bus.frames_published();
    uint32_t dropped = encoder ? encoder->frames_dropped() : 0;
    std::printf("  [%4.1f s] bus: %2llu frames, %zu sink%s%s", since_start(), (unsigned long long)(pub - last_published),
                bus.sink_count(), bus.sink_count() == 1 ? "" : "s", encoder ? "" : "\n");
    if (encoder) std::printf(", %u picture%s dropped by the encoder\n", dropped - last_dropped, dropped - last_dropped == 1 ? "" : "s");
    for (Viewer* v : {&a, &b}) {
      if (!v->frames && !v->waited) continue;
      std::printf("           %s: %2d frames (%d key) %6.0f kbit/s, delay avg %5.2f max %6.2f ms", v->name, v->frames,
                  v->keyframes, v->bytes * 8 / 1000.0, v->frames ? v->delay_sum_us / 1000.0 / v->frames : 0.0,
                  v->delay_max_us / 1000.0);
      if (v->waited) std::printf(", %d thrown away waiting for a keyframe", v->waited);
      if (v->gaps) std::printf(", %d gap%s in picture numbers", v->gaps, v->gaps == 1 ? "" : "s");
      std::printf("\n");
      v->frames = v->keyframes = v->waited = v->gaps = 0;
      v->bytes = 0;
      v->delay_sum_us = v->delay_max_us = 0;
    }
    last_published = pub;
    last_dropped = dropped;
    loop.add_timer(1000, report);
  };
  loop.add_timer(1000, report);

  loop.run();
  if (b.out) {
    std::fclose(b.out);
    std::printf("\nwrote what viewer B received to %s (try: ./build/h264_info %s, ffplay %s)\n", out_path.c_str(),
                out_path.c_str(), out_path.c_str());
  }
  std::printf("posted callbacks run by the loop: %llu\n", (unsigned long long)loop.posted_run());
  return 0;
}
