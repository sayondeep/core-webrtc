// media/file_source.cpp — see file_source.h. Step 30a.

#include "media/file_source.h"

#include <cmath>

#include "h264/access_unit.h"
#include "media/frame_bus.h"
#include "platform/platform.h"

namespace wr::media {

FileSource::FileSource(EventLoop& loop, Bytes annex_b, double fps, bool repeat)
    : loop_(loop), data_(std::move(annex_b)), repeat_(repeat) {
  h264::Stream s = h264::analyze(data_.data(), data_.size());
  if (!s.errors.empty()) {
    error_ = s.errors.front();
    return;
  }
  // Only units with a picture are frames. Step 27 keeps SPS/PPS/SEI in the
  // access unit of the picture they come with, so a keyframe carries them.
  for (const h264::AccessUnit& au : s.units)
    if (au.has_picture()) units_.push_back({au.offset, au.size, au.idr});
  if (units_.empty()) {
    error_ = "no frames in the file";
    return;
  }
  if (!units_.front().keyframe) {
    error_ = "the file does not start with a keyframe";
    return;
  }
  if (fps <= 0 && !s.params.sps.empty()) fps = s.params.sps.begin()->second.frame_rate();
  fps_ = fps > 0 ? fps : 30;
}

FileSource::~FileSource() { stop(); }

bool FileSource::start(FrameBus& bus) {
  if (!ok() || bus_) return false;
  bus_ = &bus;
  next_ = 0;
  index_ = 0;
  keyframe_wanted_ = false;
  start_ms_ = EventLoop::now_ms();
  tick();  // the first frame now
  return true;
}

void FileSource::stop() {
  if (!bus_) return;
  loop_.cancel_timer(timer_);
  bus_ = nullptr;
}

void FileSource::tick() {
  if (!bus_) return;
  if (next_ >= units_.size()) {
    if (!repeat_) {
      stop();
      return;
    }
    next_ = 0;  // around again: the file starts with a keyframe
  }
  if (keyframe_wanted_) {
    // Skip to the next keyframe (wrapping round to the first if need be).
    while (!units_[next_].keyframe) {
      next_ = (next_ + 1) % units_.size();
      skipped_++;
    }
    keyframe_wanted_ = false;
  }
  const Unit& u = units_[next_++];
  Bytes bytes(data_.begin() + long(u.offset), data_.begin() + long(u.offset + u.size));
  FramePtr f = make_h264_frame(std::move(bytes), platform::now_us(), index_++);
  FrameBus* bus = bus_;
  bus->publish(f);  // a sink may stop us from inside publish()
  if (!bus_) return;

  // Schedule from the start time, not from "now": timers fire a little late,
  // and adding one period to each late firing would let the clock drift.
  int64_t due = start_ms_ + std::llround(index_ * 1000.0 / fps_);
  int64_t wait = due - EventLoop::now_ms();
  timer_ = loop_.add_timer(wait > 0 ? wait : 0, [this] { tick(); });
}

}  // namespace wr::media
