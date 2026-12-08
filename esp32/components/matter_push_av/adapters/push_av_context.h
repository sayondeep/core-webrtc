// push_av_context.h — Step C1.25a: what the adapters share (internal to the component).

#pragma once

#include <cstdint>
#include <memory>

#include "push_av_camera.h"
#include "recorder/recorder_control.h"

namespace matter_push_av_camera {

struct Context {
  Options options;
  // Today both sides of RecorderControl are this chip. In the split, `control` is the link's
  // implementation and `local` (frames, the camera side) lives on the other chip.
  // Null until start_recorders(): their thread's event loop opens a socket, and add() runs
  // before Matter has started lwIP (found on the P4: an assert in lwIP's socket()).
  std::unique_ptr<wr::recorder::LocalRecorders> local;
  wr::recorder::RecorderControl* control = nullptr;
};
Context* context();  // null before add()
// The recorders and their thread, made at the first recording (the network is up by then).
// Returns the control side, or null before add().
wr::recorder::RecorderControl* start_recorders();

// connectedhomeip's Transport::SendVideo() carries bytes and a time in milliseconds. What the
// recorder also wants — the exact capture time, the keyframe flag, the frame counter — rides
// beside it: set by video_frame() around the call, on the same thread.
struct FrameMeta {
  const uint8_t* data = nullptr;  // the frame these belong to (null: none)
  int64_t capture_us = 0;
  bool keyframe = false;
  int64_t index = -1;
};
FrameMeta& current_frame();

}  // namespace matter_push_av_camera
