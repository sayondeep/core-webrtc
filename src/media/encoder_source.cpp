// media/encoder_source.cpp — see encoder_source.h. Step 30a.

#include "media/encoder_source.h"

#include <chrono>

#include "media/frame.h"
#include "media/frame_bus.h"
#include "platform/platform.h"

namespace wr::media {

EncoderSource::EncoderSource(EventLoop& loop, Options options, PictureProvider provider)
    : loop_(loop), options_(options), provider_(std::move(provider)) {
  // Build one encoder now just to check the settings; the thread makes its own.
  h264::PcmEncoder check(options_.encoder);
  if (!check.ok()) error_ = check.error();
  else if (!provider_) error_ = "no picture provider";
  else if (options_.max_in_flight < 1) error_ = "max_in_flight must be at least 1";
}

EncoderSource::~EncoderSource() { stop(); }

bool EncoderSource::start(FrameBus& bus) {
  if (!ok() || shared_) return false;
  shared_ = std::make_shared<Shared>();
  shared_->bus = &bus;
  stop_ = false;
  keyframe_wanted_ = false;
  encoded_ = 0;
  dropped_ = 0;
  std::shared_ptr<Shared> shared = shared_;
  thread_ = platform::start_thread("encoder", options_.stack_bytes, options_.priority,
                                   [this, shared] { run_thread(shared); }, options_.core);
  return true;
}

void EncoderSource::stop() {
  if (!shared_) return;
  stop_ = true;
  if (thread_.joinable()) thread_.join();  // at most one frame period
  shared_->bus = nullptr;                   // frames still queued in the loop go nowhere
  shared_.reset();
}

void EncoderSource::run_thread(std::shared_ptr<Shared> shared) {
  h264::PcmEncoder enc(options_.encoder);  // a new stream: starts with SPS PPS IDR
  const int64_t period_us = int64_t(1e6 * options_.encoder.fps_den / options_.encoder.fps_num);
  int64_t next_us = platform::now_us();
  uint32_t n = 0;

  while (!stop_) {
    // Wait for the frame time, in short naps so stop() never waits long.
    for (int64_t now = platform::now_us(); now < next_us && !stop_; now = platform::now_us()) {
      int64_t nap = next_us - now;
      std::this_thread::sleep_for(std::chrono::microseconds(nap < 10000 ? nap : 10000));
    }
    if (stop_) break;

    const int64_t capture_us = platform::now_us();
    const h264::Picture& pic = provider_(n);
    bool force = keyframe_wanted_.exchange(false);

    if (shared->in_flight.load() >= options_.max_in_flight) {
      // The loop is behind: drop this PICTURE, before encoding it (a camera
      // would requeue the buffer). The encoder never sees it, so the next
      // P-frame predicts from the last frame it did encode — exactly what
      // the decoder has. The stream stays decodable, no keyframe needed:
      // the video just stutters. (Dropping an ENCODED frame instead would
      // break the chain until the next keyframe. Encoders under load drop
      // pictures, never frames; libwebrtc does the same.)
      if (force) keyframe_wanted_ = true;  // keep a pending request for the next picture
      dropped_++;
    } else {
      Bytes bytes = enc.encode(pic, force);
      encoded_++;
      last_frame_us_ = uint32_t(platform::now_us() - capture_us);
      FramePtr f = make_h264_frame(std::move(bytes), capture_us, n);
      shared->in_flight++;
      loop_.post([shared, f] {
        shared->in_flight--;
        if (shared->bus) shared->bus->publish(f);
      });
    }
    // Let lower-priority tasks on this core run, even when we are behind: on
    // the ESP32 the idle task must get the CPU now and then, or the task
    // watchdog fires (seen in Step 31 with the encoder pinned to CPU 1).
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    n++;
    next_us += period_us;
    // Fell more than a frame behind (a slow provider)? Do not race to catch
    // up with a burst of frames; carry on from now.
    int64_t now = platform::now_us();
    if (next_us < now - period_us) next_us = now;
  }
}

}  // namespace wr::media
