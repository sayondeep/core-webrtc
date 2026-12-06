// media/camera_source.cpp — see camera_source.h. Step 37.

#include "media/camera_source.h"

#include <chrono>

#include "media/frame.h"
#include "media/frame_bus.h"
#include "platform/platform.h"

namespace wr::media {

CameraSource::CameraSource(EventLoop& loop, Camera& camera, Options options)
    : loop_(loop), camera_(camera), options_(options) {
  if (options_.max_in_flight < 1) options_.max_in_flight = 1;
}

CameraSource::~CameraSource() { stop(); }

bool CameraSource::start(FrameBus& bus) {
  if (shared_) return false;
  if (!camera_.start()) return false;  // streaming on; its first frame is a keyframe
  shared_ = std::make_shared<Shared>();
  shared_->bus = &bus;
  stop_ = false;
  posted_ = dropped_ = misses_ = 0;
  std::shared_ptr<Shared> shared = shared_;
  thread_ = platform::start_thread("camera", options_.stack_bytes, options_.priority,
                                   [this, shared] { run_thread(shared); }, options_.core);
  return true;
}

void CameraSource::stop() {
  if (!shared_) return;
  stop_ = true;
  if (thread_.joinable()) thread_.join();  // at most one frame time: next_frame() returns
  camera_.stop();
  shared_->bus = nullptr;  // frames still queued in the loop go nowhere
  shared_.reset();
}

void CameraSource::request_keyframe() {
  keyframe_requests_++;
  camera_.force_keyframe();  // thread-safe: the encoder's next frame is an IDR
}

void CameraSource::run_thread(std::shared_ptr<Shared> shared) {
  uint32_t index = 0;
  CameraFrame cf;
  while (!stop_) {
    // The loop is behind: take the picture and give it back unencoded.
    const bool encode = shared->in_flight.load() < options_.max_in_flight;
    const int64_t t0 = platform::now_us();
    if (!camera_.next_frame(cf, encode)) {
      misses_++;
      // A camera that fails at once must not spin this thread at 100 %.
      if (platform::now_us() - t0 < 1000) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
    if (!encode) {
      dropped_++;
      continue;
    }
    last_frame_us_ = uint32_t(platform::now_us() - cf.capture_us);
    FramePtr f = make_h264_frame(std::move(cf.annex_b), cf.capture_us, index++);
    cf.annex_b = Bytes();
    shared->in_flight++;
    posted_++;
    loop_.post([shared, f] {
      shared->in_flight--;
      if (shared->bus) shared->bus->publish(f);
    });
  }
}

}  // namespace wr::media
