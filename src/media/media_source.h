// media/media_source.h — anything that produces encoded frames (Step 30a).
//
// Three kinds, one interface, so the rest of the system cannot tell them apart:
//   FileSource     an .h264 file, played at its frame rate     (desktop tests, Step 36 on the P4)
//   EncoderSource  our own encoder (Step 28) in its own thread (a camera stand-in)
//   CameraSource   esp_video capture + esp_h264 encoder        (Step 37)
//
// What a viewer or recorder needs from a source, and nothing more:
//   start / stop        run only while someone watches (the frame bus decides)
//   request_keyframe()  a viewer joined or lost packets (PLI, Step 33); on the
//                       P4: esp_h264_enc_force_idr()
//   set_bitrate()       congestion control (B1) turns the encoder up or down
//
// Threads: start/stop/request_keyframe/set_bitrate are called on the loop's
// thread. A source may work in a thread of its own, but hands every frame to
// the loop with EventLoop::post(); FrameBus::publish() runs on the loop thread.

#pragma once

#include <cstdint>

namespace wr::media {

class FrameBus;

class MediaSource {
 public:
  virtual ~MediaSource() = default;
  // Begin producing frames into `bus` (publish() on the loop thread). The
  // first frame should be a keyframe. False if the source cannot run.
  virtual bool start(FrameBus& bus) = 0;
  // Stop producing. Frames already on their way to the loop are dropped.
  virtual void stop() = 0;
  virtual bool running() const = 0;
  // Make the next frame a keyframe, as soon as possible.
  virtual void request_keyframe() = 0;
  // Bits per second. Sources that cannot (a file) ignore it.
  virtual void set_bitrate(uint32_t /*bps*/) {}
};

}  // namespace wr::media
