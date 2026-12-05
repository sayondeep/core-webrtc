// media/file_source.h — an .h264 file played as if a camera were sending it (Step 30a).
//
// The file is cut into access units once (Step 27's analyzer); a loop timer
// then publishes one frame per frame period, stamped with the time it is
// published, as a camera stamps a picture when it is captured. At the end it
// starts again from the first frame (which must be a keyframe).
//
// request_keyframe(): a file cannot encode a new keyframe, so it skips ahead
// to the next one it has. The picture jumps forward, but the viewer can
// decode again: what a real camera does with force_idr(), the cheap way.
//
// Runs entirely on the loop's thread (timers), no thread of its own.

#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"
#include "media/media_source.h"

namespace wr::media {

class FileSource : public MediaSource {
 public:
  // `fps` <= 0: the SPS's VUI frame rate, or 30 without one.
  FileSource(EventLoop& loop, Bytes annex_b, double fps = 0, bool repeat = true);
  ~FileSource() override;

  bool ok() const { return error_.empty(); }
  const std::string& error() const { return error_; }
  double fps() const { return fps_; }
  size_t frame_count() const { return units_.size(); }

  bool start(FrameBus& bus) override;
  void stop() override;
  bool running() const override { return bus_ != nullptr; }
  void request_keyframe() override { keyframe_wanted_ = true; }

  uint32_t frames_sent() const { return index_; }
  uint32_t frames_skipped() const { return skipped_; }  // jumped over to reach a keyframe

 private:
  struct Unit {
    size_t offset, size;
    bool keyframe;
  };
  void tick();

  EventLoop& loop_;
  Bytes data_;
  std::vector<Unit> units_;
  double fps_ = 30;
  bool repeat_;
  std::string error_;

  FrameBus* bus_ = nullptr;
  EventLoop::TimerId timer_ = 0;
  int64_t start_ms_ = 0;
  size_t next_ = 0;     // next unit to send
  uint32_t index_ = 0;  // frames sent since start()
  uint32_t skipped_ = 0;
  bool keyframe_wanted_ = false;
};

}  // namespace wr::media
