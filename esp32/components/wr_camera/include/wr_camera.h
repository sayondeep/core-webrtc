// wr_camera.h — the SC2336 camera and the P4's hardware H.264 encoder (Step 37).
//
// What Step 35 measured, built in:
//   - Opened ONCE, early: esp_video, the sensor mode, three capture buffers
//     (3 MB each at 1080p) and the encoder with its output buffer. A large
//     block may not be found later (PSRAM fragments); start()/stop() only
//     switch streaming on and off.
//   - 1080p30 is not reachable with the camera running (~27 fps): the modes
//     offered are 1080p25 and 720p30 (the sensor switches at run time).
//   - The capture buffer carries no timestamp: frames are stamped at DQBUF.
//   - force_idr() gives an IDR on the very next frame; the GOP restarts.
//   - The SPS says Constrained Baseline and the level (4.0/4.1 at 1080p,
//     3.1 at 720p): opening encodes one frame to learn it, so the SDP can
//     announce it before the first viewer (profile_level_id()).
//
// Thread rules: next_frame() on ONE thread (the capture thread);
// force_keyframe() and set_bitrate() from any thread — they only set a flag
// the capture thread applies before its next encode, so the encoder is only
// ever touched from one thread.

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "media/camera_source.h"

namespace wr_camera {

struct Config {
  int width = 1920, height = 1080, fps = 25;  // 1080p25 or 1280x720 at 30
  uint32_t bitrate = 4'000'000;
  int gop = 0;          // frames between IDRs; 0 = 2 s
  // The QP range. esp_h264's rate control swings the QP over the WHOLE range
  // allowed, every second (measured: 10..45 -> 20..45, 20..40 -> 20..40):
  // the "quality pulsing" Step 35 saw. A narrow range makes it close to
  // constant quality: 28..34 stayed at 28, sharp, 2.75 Mbit/s for a 4 Mbit/s
  // target on a mostly still scene. The bitrate then follows the scene (more
  // motion, more bits) up to what QP 34 needs. Not measured with much motion.
  int qp_min = 28;
  int qp_max = 34;
};

// The average colour of the picture: neutral grey/white has U = V = 128.
// (Step 35's recordings were green: U and V below 128.)
struct ColorStats {
  double y = 0, u = 0, v = 0;
  uint32_t frames = 0;  // pictures sampled so far
};

class P4Camera : public wr::media::Camera {
 public:
  // Opens the camera (esp_video is initialised on first use); nullptr and
  // *error on failure. One camera per board.
  static std::unique_ptr<P4Camera> open(const Config& config, std::string* error);
  ~P4Camera() override;

  bool start() override;
  void stop() override;
  bool next_frame(wr::media::CameraFrame& out, bool encode) override;
  void force_keyframe() override { want_idr_ = true; }
  void set_bitrate(uint32_t bps) override { want_bitrate_ = bps; }

  const Config& config() const { return cfg_; }
  const std::string& profile_level_id() const { return plid_; }  // e.g. "42c028"
  const std::string& sensor_mode() const { return sensor_mode_; }
  ColorStats color() const;
  uint32_t last_encode_us() const { return last_encode_us_; }
  // The QP of the frames since the last call (read from each frame's slice
  // header with our Step 27 parser): a wide swing within a GOP is the
  // "quality pulsing" Step 35 saw. Resets the window.
  struct QpWindow {
    int min = 0, max = 0, frames = 0;
    double avg = 0;
    int idr_qp = 0;  // the last IDR's
  };
  QpWindow take_qp();

 private:
  struct Impl;
  explicit P4Camera(const Config& c);
  bool queue_all();
  void sample_color(const uint8_t* yuv);

  Config cfg_;
  std::unique_ptr<Impl> impl_;
  std::string plid_, sensor_mode_;
  std::atomic<bool> want_idr_{false};
  std::atomic<uint32_t> want_bitrate_{0};
  std::atomic<uint32_t> last_encode_us_{0};
  bool streaming_ = false;
  // Colour statistics, written by the capture thread.
  std::atomic<uint32_t> color_frames_{0};
  std::atomic<uint32_t> y_x100_{0}, u_x100_{0}, v_x100_{0};
  // QP window (capture thread writes, any thread takes): packed in atomics.
  std::atomic<int> qp_min_{99}, qp_max_{0}, qp_frames_{0}, qp_sum_{0}, idr_qp_{0};
};

}  // namespace wr_camera
