// media/frame_bus.h — one encoded stream, delivered to every sink (Step 30a).
//
// The P4 can encode ONE 1080p30 stream (Step 29's facts table), but a
// camera must serve several WebRTC viewers and a recording at once. So the
// encoder's output goes onto a bus; each sink gets the same FramePtr (a
// reference, not a copy) and does its own thing with it:
//
//   source ──publish(frame)──> bus ──on_frame──> viewer 1   (RTP, its own SRTP key)
//                                  ──on_frame──> viewer 2
//                                  ──on_frame──> recorder   (keeps frames for seconds)
//
// Rules:
//   - A sink NEVER blocks the bus. on_frame() runs on the loop's thread, the
//     same thread as every socket: a sink that waits holds up the network and
//     every other sink. Slow work (an upload) keeps the FramePtr and works later.
//   - The source runs while at least one sink is attached: the first attach
//     starts it, the last detach stops it. The number of sinks is what Matter
//     calls a stream's ReferenceCount.
//   - Keyframe requests from all sinks go through the bus to the one source.
//     Each viewer limits its own first (Step 33, rtp/keyframe_requests.h: it
//     knows its RTT and its pacer); two requests before the source's next
//     picture give one keyframe, which every sink then sees.
//   - Not thread-safe: loop thread only. A source in another thread posts.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "media/frame.h"
#include "media/media_source.h"

namespace wr::media {

class FrameSink {
 public:
  virtual ~FrameSink() = default;
  virtual void on_frame(const FramePtr& frame) = 0;
};

class FrameBus {
 public:
  explicit FrameBus(MediaSource* source = nullptr) : source_(source) {}
  ~FrameBus();
  FrameBus(const FrameBus&) = delete;
  FrameBus& operator=(const FrameBus&) = delete;

  // Attaching the first sink starts the source; detaching the last stops it.
  // A sink attached while the stream runs gets frames from the next one on —
  // a viewer must then wait for a keyframe (or ask for one), a recorder may not care.
  void attach(FrameSink* sink);
  void detach(FrameSink* sink);  // safe from inside that sink's on_frame()
  size_t sink_count() const { return sinks_.size(); }

  // From the source (loop thread): hand the frame to every sink.
  void publish(const FramePtr& frame);

  // From any sink: the source should send a keyframe soon.
  void request_keyframe();
  // Step 39b: the bitrate controller turns the one encoder up or down (for
  // every viewer: they share it). A file source ignores it.
  void set_bitrate(uint32_t bps) {
    if (source_) source_->set_bitrate(bps);
  }

  uint64_t frames_published() const { return published_; }
  uint64_t keyframe_requests() const { return keyframe_requests_; }

 private:
  MediaSource* source_;
  std::vector<FrameSink*> sinks_;
  uint64_t published_ = 0;
  uint64_t keyframe_requests_ = 0;
};

}  // namespace wr::media
