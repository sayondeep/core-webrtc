// recorder.h — Step C1.20b: the recorder's public C++ interface. Frames in,
// CMAF uploads out, from one object; the C interface (cmaf_recorder.h) wraps it.
//
//   camera / encoder thread(s)                the recorder's thread (its EventLoop)
//     push_frame(track, Annex B, capture_us,  ─►  queue ─► Producer (an IngestSession, or a
//                keyframe): a copy, at once                 profile's: Matter's Transport)
//                                                             └► Uploader ─► SocketDriver ─► network
//                                               every event is called from here
//
// THREADS. The recorder runs on ONE thread with its own EventLoop (or on the
// app's loop, RecorderConfig::loop). push_frame() is the only call meant for
// other threads: it copies the frame, queues it under a short lock and wakes the
// loop — the camera is never held up by TLS or the network. Events come on the
// recorder's thread: return quickly.
//
// FRAMES. Annex B as encoders make it (start codes, SPS/PPS with keyframes) and
// a capture time from any monotonic clock, in microseconds — the fields of
// Track A's media::Frame. Parameter sets: given in add_video_track(), or taken
// from the first keyframe. Frames before a track's first keyframe are dropped.
// Decode time = capture time since the first keyframe, at 90 kHz; UTC = the
// clock at that first keyframe plus the same offset (one timeline, even if the
// wall clock jumps).
//
// THE QUEUE. Bounded in bytes. Full: the frame is dropped, and so is every frame
// of that track until its next keyframe — a P-frame without its predecessors
// cannot be decoded. Reported as a `dropped` event. (C1.23: the real policy.)

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"
#include "ingest/producer.h"
#include "upload/uploader.h"

namespace wr::upload {
class SocketDriver;
}

namespace wr::recorder {

struct VideoTrack {
  std::string name = "video";         // the track's id and folder: letters, digits, '_', '-', '.'
  uint32_t fps_milli = 0;             // frames per 1000 s, for the manifests (0: not stated)
  uint32_t bitrate = 0;               // the encoder's, bits per second (manifests, btrt): required
  uint32_t keyframe_interval_ms = 0;  // the encoder's; must divide the segment duration
  Bytes sps, pps;                     // empty: from the first keyframe
};

enum class EventType { started, connection, uploaded, lost, dropped, problem, failed, stopped };
const char* event_name(EventType t);

struct Event {
  EventType type;
  std::string path;   // uploaded, lost
  int status = 0;     // uploaded: the HTTP status
  int attempt = 0;    // uploaded
  uint64_t count = 0; // dropped: frames since the last report
  std::string text;   // connection: state and why; lost, dropped, problem, failed: why
};

struct RecorderConfig {
  std::string url;                  // https://host[:port]/publishing/point/
  upload::UploaderConfig upload;    // TLS (roots, identity), resend budget, timeouts; its endpoint comes from `url`
  ingest::IngestConfig ingest;      // the generic profile: interface, segment and chunk durations ...
  ingest::ProducerFactory producer; // a profile's own (Matter's); empty: an IngestSession with `ingest`
  size_t frame_queue_bytes = 4u << 20;
  std::function<int64_t()> utc_now_ms;  // empty: the system clock
  EventLoop* loop = nullptr;        // run on this loop (its thread); null: the recorder's own thread
  int core = -1;                    // own thread: pinned to this core (-1: any)
  int priority = 5;
  size_t stack_bytes = 16384;
};

class Recorder {
 public:
  Recorder(RecorderConfig config, std::function<void(const Event&)> on_event);
  ~Recorder();  // stops at once: no last segment, no waiting (call stop() first for that)
  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;

  // Before start(). Returns the track's index for push_frame().
  int add_video_track(const VideoTrack& track, std::string* error = nullptr);
  // Ready for frames; the recording begins with the first keyframe of track 0.
  bool start(std::string* error = nullptr);
  // From any thread. False: not taken (not started, stopped, or dropped — see the events).
  bool push_frame(size_t track, const uint8_t* annex_b, size_t size, int64_t capture_us, bool keyframe);
  // The last segment and the closing manifests, then wait for the uploads — at most wait_ms.
  // Own thread: blocks until `stopped`. On the app's loop: begins it, `stopped` follows.
  bool stop(int64_t wait_ms);

  struct Stats {
    uint64_t frames = 0;            // pushed and recorded
    uint64_t dropped_queue = 0;     // dropped because the queue was full (and until the next keyframe)
    uint64_t dropped_waiting = 0;   // dropped before a track's first keyframe
    uint64_t lost = 0;              // segments the uploader gave up
  };
  Stats stats() const;
  bool failed() const { return run_ == Run::failed; }

 private:
  enum class Run { idle, armed, recording, stopping, stopped, failed };
  struct Track {
    VideoTrack config;
    bool keyed = false;
    uint64_t last_decode = 0;
    bool any = false;
  };
  struct Frame {
    size_t track;
    Bytes data;
    int64_t capture_us;
    bool keyframe;
  };

  void drain();
  void process(Frame& f);
  bool open(size_t track, int64_t capture_us, std::string* error);
  void begin_stop(int64_t wait_ms);
  void finish_stop();
  void fail(const std::string& why);
  void emit(Event e);
  void report();
  int64_t utc_now();

  RecorderConfig config_;
  std::function<void(const Event&)> on_event_;
  std::unique_ptr<EventLoop> own_loop_;
  EventLoop* loop_ = nullptr;
  std::thread thread_;
  std::unique_ptr<upload::Uploader> uploader_;
  std::unique_ptr<upload::SocketDriver> driver_;
  std::unique_ptr<ingest::Producer> producer_;
  std::vector<Track> tracks_;
  std::atomic<Run> run_{Run::idle};

  // Shared with push_frame()'s threads.
  mutable std::mutex mutex_;
  std::deque<Frame> queue_;
  size_t queued_bytes_ = 0;
  bool wake_posted_ = false;
  std::vector<bool> dropping_;  // per track: dropping until a keyframe
  uint64_t dropped_queue_ = 0;

  // The loop's own.
  int64_t first_capture_us_ = 0;
  int64_t utc0_ = 0;
  size_t problems_seen_ = 0;
  uint64_t reported_drops_ = 0;
  std::atomic<uint64_t> frames_{0}, dropped_waiting_{0}, lost_{0};
  int64_t stop_deadline_ = 0;
  std::function<void()> stop_check_;
  std::condition_variable stopped_cv_;
  std::mutex stopped_mutex_;
  bool stopped_flag_ = false;
};

}  // namespace wr::recorder
