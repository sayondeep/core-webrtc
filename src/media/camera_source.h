// media/camera_source.h — a camera with a hardware encoder as a frame-bus source (Step 37).
//
// The P4's camera and encoder (Step 35) delivered to the frame bus (Step 30a):
//
//   capture thread:  camera.next_frame() ──> Frame ──post──> loop ──> FrameBus ──> viewers, recorder
//                    (DQBUF, stamp, hardware encode, QBUF)
//
// The camera itself is behind a small interface, `Camera`, so the logic here
// — threads, start/stop by the bus, keyframe requests, dropping when the loop
// falls behind — is the same on the Mac (a fake camera, in the tests) and on
// the board (esp32/components/wr_camera: esp_video + esp_h264).
//
// What Step 35 taught, and where it shows here:
//   - Capture and encode in ONE thread: the encoder is hardware, the CPU only
//     waits, and a frame is encoded before the next one arrives (~37 ms at
//     1080p with the camera running, ~17 ms at 720p).
//   - The driver gives no capture time: the camera stamps each frame when it
//     is dequeued (platform::now_us, the clock RTP and RTCP use).
//   - Everything big is allocated when the camera is OPENED (at boot, while
//     the PSRAM is in one piece); start()/stop() only switch streaming.
//   - A keyframe request is `force_idr()`: the very next frame (and the GOP
//     restarts there).
//
// When the loop falls behind, a PICTURE is dropped before encoding (the
// camera dequeues and requeues it), never an encoded frame: the stream stays
// decodable (see media/encoder_source.h for the reasoning).

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

#include "core/bytes.h"
#include "core/loop.h"
#include "media/media_source.h"

namespace wr::media {

// One encoded frame from the camera.
struct CameraFrame {
  Bytes annex_b;          // one access unit, Annex B
  int64_t capture_us = 0;  // when the picture was dequeued (steady clock)
  bool keyframe = false;
};

// A camera with an encoder: opened (and its buffers allocated) before use.
// next_frame() is called on the capture thread only; force_keyframe() and
// set_bitrate() may be called from any thread.
class Camera {
 public:
  virtual ~Camera() = default;
  virtual bool start() = 0;  // streaming on; the next encoded frame is a keyframe
  virtual void stop() = 0;   // streaming off
  // Wait for the next picture (about one frame time). encode = false: take it
  // and give it back unencoded (a dropped picture). False: no picture (not
  // started, stopped, a timeout or an error); the caller just tries again.
  virtual bool next_frame(CameraFrame& out, bool encode) = 0;
  virtual void force_keyframe() = 0;
  virtual void set_bitrate(uint32_t bps) = 0;
};

class CameraSource : public MediaSource {
 public:
  struct Options {
    int max_in_flight = 4;      // frames posted but not yet published
    size_t stack_bytes = 8192;  // the capture thread (ESP32)
    // The hardware does the work, so the thread mostly waits: it may run
    // above the network loop (unlike Step 31's software encoder) and be
    // pinned away from Wi-Fi's core.
    int priority = 5;
    int core = -1;
  };

  // The camera must outlive the source.
  CameraSource(EventLoop& loop, Camera& camera, Options options);
  CameraSource(EventLoop& loop, Camera& camera) : CameraSource(loop, camera, Options{}) {}
  ~CameraSource() override;

  bool start(FrameBus& bus) override;
  void stop() override;
  bool running() const override { return shared_ != nullptr; }
  void request_keyframe() override;
  void set_bitrate(uint32_t bps) override { camera_.set_bitrate(bps); }

  uint32_t frames_posted() const { return posted_; }
  uint32_t pictures_dropped() const { return dropped_; }  // the loop was behind
  uint32_t misses() const { return misses_; }              // next_frame() gave nothing
  uint32_t keyframe_requests() const { return keyframe_requests_; }
  // From dequeue to the frame being handed to the loop: the encode time, µs.
  uint32_t last_frame_us() const { return last_frame_us_; }

 private:
  // See media/encoder_source.h: posted callbacks hold this, not the source.
  struct Shared {
    FrameBus* bus = nullptr;
    std::atomic<int> in_flight{0};
  };
  void run_thread(std::shared_ptr<Shared> shared);

  EventLoop& loop_;
  Camera& camera_;
  Options options_;
  std::shared_ptr<Shared> shared_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<uint32_t> posted_{0}, dropped_{0}, misses_{0}, keyframe_requests_{0}, last_frame_us_{0};
};

}  // namespace wr::media
