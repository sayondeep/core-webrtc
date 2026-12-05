// media/encoder_source.h — our own encoder (Step 28) in its own thread: a
// camera stand-in (Step 30a).
//
// Built the way the P4 camera will be (Step 37), so the hand-over is
// exercised long before the hardware is involved:
//
//   encoder thread (its own stack, priority, name)         loop thread
//   ─────────────────────────────────────────────         ───────────────────────────
//   wait for the next frame time
//   capture_us = now        <- the capture time
//   picture = provider(n)   <- camera: DQBUF
//   bytes = encode(picture) <- camera: esp_h264_enc_process
//   frame = make_h264_frame(...)
//   loop.post(publish frame) ───────────────────────────>  bus.publish(frame) -> sinks
//
// Frames IN FLIGHT: posted but not yet published. If the loop falls behind
// (a slow sink, a burst of network work), they pile up. A camera has only a
// few buffers, and a queue that grows without limit would eat the memory, so
// past `max_in_flight` the next PICTURE is dropped before it is encoded. The
// encoder never sees it, so the stream stays decodable (the video stutters);
// dropping an already encoded frame would break every frame after it until
// the next keyframe.
//
// request_keyframe() (loop thread) sets a flag the encoder thread reads before
// the next frame: the P4's esp_h264_enc_force_idr() works the same way.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "core/loop.h"
#include "h264/pcm_encoder.h"
#include "media/media_source.h"

namespace wr::media {

class EncoderSource : public MediaSource {
 public:
  // Called on the ENCODER thread for picture n (0, 1, 2 ...); the picture must
  // stay valid until the next call. The camera's DQBUF, in other words.
  using PictureProvider = std::function<const h264::Picture&(uint32_t n)>;

  struct Options {
    h264::EncoderConfig encoder;  // size, frame rate (fps_num / fps_den), keyframe interval
    int max_in_flight = 4;        // frames posted but not yet published
    size_t stack_bytes = 8192;    // the encoder thread's stack (ESP32)
    // Its FreeRTOS priority and CPU (ESP32). A SOFTWARE encoder is busy all
    // the time it works; above the network loop's priority on the loop's core
    // it would starve the loop (nothing gets sent). The P4 camera's hardware
    // encoder waits for the hardware instead, and can run higher.
    int priority = 1;
    int core = -1;                // -1: any
  };

  EncoderSource(EventLoop& loop, Options options, PictureProvider provider);
  ~EncoderSource() override;

  bool ok() const { return error_.empty(); }
  const std::string& error() const { return error_; }

  bool start(FrameBus& bus) override;
  void stop() override;
  bool running() const override { return shared_ != nullptr; }
  void request_keyframe() override { keyframe_wanted_ = true; }

  uint32_t frames_encoded() const { return encoded_; }
  uint32_t frames_dropped() const { return dropped_; }
  // Time to take (draw) and encode the last picture, µs: must stay under the
  // frame period (33 333 µs at 30 fps), or the frame rate drops.
  uint32_t last_frame_us() const { return last_frame_us_; }

 private:
  // What the posted callbacks need. They may still be queued after stop(),
  // so they hold this, not the source: stop() clears `bus` and late frames go
  // nowhere. Touched only on the loop thread, except `in_flight`.
  struct Shared {
    FrameBus* bus = nullptr;
    std::atomic<int> in_flight{0};
  };
  void run_thread(std::shared_ptr<Shared> shared);

  EventLoop& loop_;
  Options options_;
  PictureProvider provider_;
  std::string error_;
  std::shared_ptr<Shared> shared_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> keyframe_wanted_{false};
  std::atomic<uint32_t> encoded_{0};
  std::atomic<uint32_t> dropped_{0};
  std::atomic<uint32_t> last_frame_us_{0};
};

}  // namespace wr::media
