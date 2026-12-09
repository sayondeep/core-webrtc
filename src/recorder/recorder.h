// recorder.h — Steps C1.20b, C1.22: the recorder's public C++ interface. Frames in,
// CMAF uploads out, from one object; the C interface (cmaf_recorder.h) wraps it.
//
//   camera / encoder thread(s)                the recorder's thread (its EventLoop)
//     push_frame(track, Annex B, capture_us,  ─►  queue ─► Producer (an IngestSession, or a
//                keyframe): a copy, at once                 profile's: Matter's Transport)
//                                                             └► Uploader ─► SocketDriver ─► network
//                                               every event is called from here
//
// THREADS. The recorder runs on ONE thread with its own EventLoop (or on the
// app's loop, RecorderConfig::loop). push_frame(), begin_clip(), extend_clip()
// and end_clip() may be called from any thread. Events — and on_keyframe_needed —
// come on the recorder's thread: return quickly.
//
// CLIPS (C1.22). After start() the recorder is ARMED: frames may flow, nothing is
// kept. A clip is what gets recorded. begin_clip() asks the app for a keyframe
// (on_keyframe_needed: the encoder makes one now) and the clip begins AT that
// keyframe — a new segment at the trigger point, so no trigger lands in the middle
// of a segment and no pre-roll buffer is needed (Matter: "a transmission caused by
// a trigger activation always begins on the segment (or key-frame) boundary").
// The clip ends at its length (capture time since its first keyframe), at
// end_clip(), or at stop(): the last segment (lmsg), the closing manifests.
// extend_clip() changes the length while it runs (Matter's augmentation). Between
// clips push_frame() takes nothing — no copy, no work. Each clip gets its own
// producer: Matter's sessions continue their numbering; the generic profile can
// put each clip in its own folder. WHEN to record (motion, commands, blind
// periods) is the caller's — upstream's PushAVTransport in the Matter app.
// RecorderConfig::continuous (the default): one clip from start() to stop().
//
// FRAMES. Annex B as encoders make it (start codes, SPS/PPS with keyframes) and
// a capture time from any monotonic clock, in microseconds — the fields of
// Track A's media::Frame. Parameter sets: given in add_video_track(), or taken
// from the clip's first keyframe. Decode time = capture time since the clip's
// first keyframe, at 90 kHz; UTC = the clock at that keyframe plus the same offset.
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
#include <set>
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

enum class EventType { clip_started, clip_ended, connection, uploaded, lost, dropped, problem, failed, stopped };
const char* event_name(EventType t);

struct Event {
  EventType type;
  std::string path;   // uploaded, lost
  int status = 0;     // uploaded: the HTTP status
  int attempt = 0;    // uploaded
  uint64_t count = 0; // dropped: frames since the last report; clip_started, clip_ended: the clip's number
  std::string text;   // clip_started: how long its keyframe took; clip_ended: why; connection: the state and
                      // why; lost, dropped, problem, failed: why
  uint64_t tag = 0;   // clip_started, clip_ended: the tag its begin_clip() gave (C1.25a)
};

struct RecorderConfig {
  std::string url;                  // https://host[:port]/publishing/point/
  upload::UploaderConfig upload;    // TLS (roots, identity), resend budget, timeouts; its endpoint comes from `url`
  ingest::IngestConfig ingest;      // the generic profile: interface, segment and chunk durations ...
  bool clip_folders = false;        // the generic profile: each clip in "clip_N/" (else they share names)
  ingest::ProducerFactory producer; // a profile's own (Matter's); empty: an IngestSession with `ingest`
  bool continuous = true;           // one clip from start() to stop(); false: clips by begin_clip()
  // On the recorder's thread when a clip needs a keyframe now (e.g. FrameBus::request_keyframe()).
  // Without it, a clip begins at the next keyframe the encoder makes on its own.
  std::function<void()> on_keyframe_needed;
  // C1.25c — during a clip, also ask for a keyframe ahead of every multiple of this since the
  // clip's first frame (give the segment duration): each segment then starts on its grid point,
  // not at whatever keyframe the encoder makes after it, so a manifest that states one nominal
  // duration is exact (players that seek by it land where the media is). 0: only the clip's first
  // keyframe is asked for. Asked `keyframe_lead_ms` early: about the encoder's reaction time (at
  // most a twentieth of the interval). Let the segmenter take a keyframe only that early
  // (SegmenterConfig::early_keyframe_ms, about a frame and a half), or another keyframe shortly
  // before the grid point starts the segment instead.
  int64_t keyframe_every_ms = 0;
  int64_t keyframe_lead_ms = 80;
  size_t frame_queue_bytes = 4u << 20;
  std::function<int64_t()> utc_now_ms;  // empty: the system clock
  EventLoop* loop = nullptr;        // run on this loop (its thread); null: the recorder's own thread
  int core = -1;                    // own thread: pinned to this core (-1: any)
  int priority = 5;
  size_t stack_bytes = 16384;
  int64_t clip_grace_ms = 2000;     // a clip with a length ends this long after it even if frames stop coming
};

class Recorder {
 public:
  static constexpr int64_t kNoEnd = -1;

  Recorder(RecorderConfig config, std::function<void(const Event&)> on_event);
  ~Recorder();  // stops at once: no last segment, no waiting (call stop() first for that)
  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;

  // Before start(). Returns the track's index for push_frame(), or -1.
  int add_video_track(const VideoTrack& track, std::string* error = nullptr);
  // Armed. With `continuous`, the one clip begins at the first keyframe of track 0.
  bool start(std::string* error = nullptr);
  // Any thread. False: not taken (not armed, no clip, or dropped — see the events).
  // `index`: the source's frame counter (media::Frame::index), -1 if none. With it the recorder
  // tells a LATE frame from a LOST one (C1.24a): with no frame missing, a jump in capture time is a
  // long frame interval — kept as it is, no filler, no frames dropped after it; only a hole in the
  // counter is a gap (filler, C1.15c2). Without it every jump of more than two frame times counts
  // as a gap.
  bool push_frame(size_t track, const uint8_t* annex_b, size_t size, int64_t capture_us, bool keyframe,
                  int64_t index = -1);

  // Any thread. A clip of `length_ms` (kNoEnd: until end_clip()), from the next keyframe of
  // track 0. During a clip: the clip goes on until at least length_ms from now. False if not armed.
  // `tag` (C1.25a): the caller's own id for this clip, given back in its clip_started and clip_ended
  // — so a controller that begins clips one after another (Matter's transport, a controller across a
  // link) knows which clip an event is about, even when the previous clip's end is still on its way.
  bool begin_clip(int64_t length_ms, uint64_t tag = 0);
  // Any thread. The running (or pending) clip's length, from its first keyframe (kNoEnd: none).
  void extend_clip(int64_t length_ms);
  // Any thread. The clip ends now (a pending one is cancelled).
  void end_clip();
  // Any thread (C1.23b). Stop NOW — Matter's SetTransportStatus Inactive: the clip ends without a
  // last segment, every queued upload is dropped and those on the wire are cancelled (RST_STREAM
  // CANCEL), then the closing manifests name only the segments the receiver accepted (the unbroken
  // run from the first). clip_ended says "aborted: N segments kept, M uploads cancelled". Between
  // clips it still drops what the last clip left queued. Armed afterwards: begin_clip() starts again
  // (with `continuous` too — Matter's Active again).
  void abort_clip();
  // Any thread (C1.23a). At most this many bits per second upload (0: no limit) — the app lowers it
  // while live view needs the link (e.g. from its pacer's busy signal). Below the video bitrate the
  // backlog fills the resend budget, then the oldest segments go and are replaced by filler.
  void set_upload_rate(uint64_t bits_per_second);
  // The clip (if any) ends, then the uploads — at most wait_ms.
  // Own thread: blocks until `stopped`. On the app's loop: begins it, `stopped` follows.
  bool stop(int64_t wait_ms);

  struct Stats {
    uint64_t frames = 0;            // recorded (in a clip)
    uint64_t clips = 0;             // begun
    uint64_t dropped_queue = 0;     // dropped because the queue was full (and until the next keyframe)
    uint64_t dropped_waiting = 0;   // dropped while a clip waited for its keyframe
    uint64_t lost = 0;              // segments the uploader gave up
    uint64_t replaced = 0;          // ... and replaced by filler (C1.23a)
    uint64_t memory_bytes = 0;      // the frame queue + the uploader (copies, HTTP/2): bounded
    uint64_t late_frames = 0;       // a long interval before them, but nothing missing: no filler (C1.24a)
    uint64_t backlog_bytes = 0;     // kept by the uploader, not yet answered (C1.24a: falling behind shows here first)
    uint64_t pending_uploads = 0;
  };
  Stats stats() const;
  bool failed() const { return run_ == Run::failed; }

 private:
  enum class Run { idle, armed, stopping, stopped, failed };
  enum class Clip { none, pending, active };
  struct Track {
    VideoTrack config;
    bool keyed = false;  // in this clip
    uint64_t last_decode = 0;
    bool any = false;
    int64_t last_index = -1;
  };
  struct Frame {
    size_t track;
    Bytes data;
    int64_t capture_us;
    bool keyframe;
    int64_t index;
  };

  void drain();
  void process(Frame& f);
  bool open_clip(int64_t capture_us, std::string* error);
  void finish_clip(uint64_t end_decode, const std::string& reason);
  uint64_t end_of_last_frame() const;
  void on_begin(int64_t length_ms, uint64_t tag);
  void on_extend(int64_t length_ms);
  void on_end();
  void on_abort();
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
  // Finished clips' producers, kept until their uploads are done: a segment lost after a clip
  // ended is still replaced (C1.23a). The newest few only.
  std::deque<std::unique_ptr<ingest::Producer>> finished_;
  void replace_lost(const std::string& path);
  // C1.23b: paths that did not arrive — lost and not (yet) replaced. An answer 2xx takes one out.
  // Small (losses only); what abort_clip()'s closing manifests leave out. Cleared per clip.
  std::set<std::string> missing_;
  uint64_t aborts_ = 0;  // a replacement asked for before an abort is not made after it
  std::vector<Track> tracks_;
  std::atomic<Run> run_{Run::idle};
  std::atomic<bool> wanted_{false};  // a clip is pending or running: push_frame() takes frames

  // Shared with push_frame()'s threads.
  mutable std::mutex mutex_;
  std::deque<Frame> queue_;
  size_t queued_bytes_ = 0;
  bool wake_posted_ = false;
  std::vector<bool> dropping_;  // per track: dropping until a keyframe
  uint64_t dropped_queue_ = 0;

  // The loop's own.
  Clip clip_ = Clip::none;
  int64_t clip_length_us_ = kNoEnd;  // from the clip's first keyframe (capture time)
  int64_t clip_requested_ms_ = 0;    // when begin_clip() came (steady clock): the keyframe's delay
  uint64_t pending_tag_ = 0, clip_tag_ = 0;  // begin_clip()'s tag: of the clip that waits, of the one that runs
  EventLoop::TimerId clip_timer_ = 0;
  int64_t first_capture_us_ = 0;
  int64_t last_capture_us_ = 0;
  int64_t next_keyframe_us_ = 0;  // keyframe_every_ms: the next grid point to ask a keyframe for
  int64_t skipped_keyframe_us_ = -1;  // a grid point not asked for: the clip was to end there
  int64_t utc0_ = 0;
  size_t problems_seen_ = 0;
  uint64_t reported_drops_ = 0;
  std::atomic<uint64_t> frames_{0}, clips_{0}, dropped_waiting_{0}, lost_{0}, backlog_{0}, pending_{0}, late_{0},
      replaced_{0}, memory_{0};
  int64_t stop_deadline_ = 0;
  std::function<void()> stop_check_;
  EventLoop::TimerId stop_timer_ = 0;  // stop_check_'s next run
  // For tasks we post to a loop that may outlive us (RecorderConfig::loop): they check it first.
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  std::function<void()> refresh_;
  EventLoop::TimerId refresh_timer_ = 0;
  std::condition_variable stopped_cv_;
  std::mutex stopped_mutex_;
  bool stopped_flag_ = false;
};

}  // namespace wr::recorder
