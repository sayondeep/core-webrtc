// media/frame_bus.cpp — see frame_bus.h. Step 30a.

#include "media/frame_bus.h"

#include <algorithm>

namespace wr::media {

FrameBus::~FrameBus() {
  if (source_ && source_->running()) source_->stop();
}

void FrameBus::attach(FrameSink* sink) {
  if (!sink || std::find(sinks_.begin(), sinks_.end(), sink) != sinks_.end()) return;
  sinks_.push_back(sink);
  if (sinks_.size() == 1 && source_ && !source_->running()) source_->start(*this);
}

void FrameBus::detach(FrameSink* sink) {
  auto it = std::find(sinks_.begin(), sinks_.end(), sink);
  if (it == sinks_.end()) return;
  sinks_.erase(it);
  if (sinks_.empty() && source_ && source_->running()) source_->stop();
}

void FrameBus::publish(const FramePtr& frame) {
  if (!frame) return;
  published_++;
  // A sink may detach itself, or another sink, while it handles the frame.
  // Walk a copy, and skip a sink that is no longer attached when its turn
  // comes (it may already be destroyed).
  std::vector<FrameSink*> now = sinks_;
  for (FrameSink* s : now)
    if (std::find(sinks_.begin(), sinks_.end(), s) != sinks_.end()) s->on_frame(frame);
}

void FrameBus::request_keyframe() {
  keyframe_requests_++;
  if (source_ && source_->running()) source_->request_keyframe();
}

}  // namespace wr::media
