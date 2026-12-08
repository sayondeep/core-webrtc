// recorder_control.h — Step C1.25a: recorders driven from somewhere else.
//
// A recorder has two neighbours. The CAMERA side gives it frames and holds the
// network connection and the upload key. The CONTROL side decides WHEN to
// record and where to: an app's own logic, a cloud's commands — or Matter's
// Push AV cluster (connectedhomeip's PushAVTransport: triggers, clip lengths,
// blind periods, session numbers).
//
//   control side                         camera side
//   ───────────────────────────────      ─────────────────────────────────────
//   open(recording)            ─────►    a Recorder: armed, nothing recorded
//   begin_clip(length, tag)    ─────►    keyframe request, the clip begins
//   extend_clip / end_clip     ─────►
//   abort_clip (stop now)      ─────►
//                              ◄─────    events: clip_started(tag), uploaded,
//                                        lost, clip_ended(tag), failed ...
//   close()                    ─────►    last uploads, then it is gone
//
// These few calls are everything that passes between the two. Today both sides
// are one program (LocalRecorders below). In the split architecture the
// control side sits on another chip, and the same calls become messages on the
// link (src/link) — frames, segments and the private key never cross it. The
// names are the recorder's, not Matter's: any controller can use them.
//
// TAGS. A controller begins clips one after another, and the end of one may
// still be on its way when it begins the next. begin_clip() takes the
// controller's own number for the clip; clip_started and clip_ended give it
// back.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/loop.h"
#include "recorder/recorder.h"

namespace wr::recorder {

class RecorderControl {
 public:
  using Id = uint32_t;  // of one open recording; never 0

  struct Recording {
    // url, TLS (roots, identity), the profile's producer, queue sizes. Clips are always begun by
    // begin_clip(): `continuous`, `loop`, `core` and `on_keyframe_needed` are the camera side's.
    RecorderConfig config;
    std::vector<VideoTrack> tracks;
  };
  // On the camera side's thread: return quickly, and take no lock that is held around close().
  using OnEvent = std::function<void(Id, const Event&)>;

  virtual ~RecorderControl() = default;

  // A recorder for this recording: armed, nothing recorded yet. What is wrong with the settings
  // comes as a `failed` event.
  virtual Id open(Recording recording, OnEvent on_event) = 0;
  // Recorder::begin_clip / extend_clip / end_clip / abort_clip for that recording.
  virtual void begin_clip(Id id, int64_t length_ms, uint64_t tag) = 0;
  virtual void extend_clip(Id id, int64_t length_ms) = 0;
  virtual void end_clip(Id id) = 0;
  virtual void abort_clip(Id id) = 0;
  // No event of this recording comes after close() returns (it waits for one that is running).
  // The recorder itself goes on in the background: a running clip ends, the uploads finish — at
  // most wait_ms — then it is destroyed.
  virtual void close(Id id, int64_t wait_ms) = 0;
};

// Both sides in one program: every recording on ONE thread and event loop (an ESP32 has no room
// for a thread per recording). Frames come from the camera's thread(s).
class LocalRecorders : public RecorderControl {
 public:
  struct Options {
    int core = -1;  // the thread: pinned to this core (-1: any)
    int priority = 5;
    size_t stack_bytes = 16384;
    // On the recorders' thread, when a clip needs a keyframe now (the encoder is shared: one
    // request serves every recording).
    std::function<void()> on_keyframe_needed;
  };
  explicit LocalRecorders(Options options);
  ~LocalRecorders() override;  // at once: recordings still open stop without their last uploads

  Id open(Recording recording, OnEvent on_event) override;
  void begin_clip(Id id, int64_t length_ms, uint64_t tag) override;
  void extend_clip(Id id, int64_t length_ms) override;
  void end_clip(Id id) override;
  void abort_clip(Id id) override;
  void close(Id id, int64_t wait_ms) override;

  // The camera side, any thread: one encoded frame for recording `id` (Recorder::push_frame).
  // False: not taken (no such recording, no clip, dropped).
  bool push_frame(Id id, size_t track, const uint8_t* annex_b, size_t size, int64_t capture_us, bool keyframe,
                  int64_t index = -1);
  // Recorder::stats() of one recording (zeros if it is gone).
  Recorder::Stats stats(Id id) const;
  size_t count() const;  // recordings not yet destroyed (open, or closing in the background)

 private:
  struct Entry {
    std::unique_ptr<Recorder> rec;  // made on the loop's thread; guarded by LocalRecorders::mutex_
    std::mutex event_mutex;         // held while on_event runs; close() takes it to cut the events
    OnEvent on_event;
    bool closing = false;           // the loop's own
  };
  std::shared_ptr<Entry> find(Id id) const;
  void erase(Id id);
  void on_recorder_event(Id id, const std::shared_ptr<Entry>& entry, const Event& e);

  Options options_;
  EventLoop loop_;
  std::thread thread_;
  mutable std::mutex mutex_;  // entries_, and each entry's `rec` pointer
  std::map<Id, std::shared_ptr<Entry>> entries_;
  Id next_id_ = 1;
};

}  // namespace wr::recorder
