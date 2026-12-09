// recorder.cpp — Steps C1.20b, C1.22: the recorder and its clips. See recorder.h.

#include "recorder/recorder.h"

#include <algorithm>
#include <chrono>

#include "mp4/avc.h"
#include "platform/platform.h"
#include "upload/socket_driver.h"

namespace wr::recorder {

const char* event_name(EventType t) {
  switch (t) {
    case EventType::clip_started: return "clip_started";
    case EventType::clip_ended: return "clip_ended";
    case EventType::connection: return "connection";
    case EventType::uploaded: return "uploaded";
    case EventType::lost: return "lost";
    case EventType::dropped: return "dropped";
    case EventType::problem: return "problem";
    case EventType::failed: return "failed";
    case EventType::stopped: return "stopped";
  }
  return "?";
}

Recorder::Recorder(RecorderConfig config, std::function<void(const Event&)> on_event)
    : config_(std::move(config)), on_event_(std::move(on_event)) {
  if (config_.loop) {
    loop_ = config_.loop;
  } else {
    own_loop_ = std::make_unique<EventLoop>();
    loop_ = own_loop_.get();
  }
}

Recorder::~Recorder() {
  if (thread_.joinable()) {
    loop_->post([this] { loop_->stop(); });
    thread_.join();
  }
  if (clip_timer_) loop_->cancel_timer(clip_timer_);
  if (refresh_timer_) loop_->cancel_timer(refresh_timer_);
  if (stop_timer_) loop_->cancel_timer(stop_timer_);  // on a shared loop the loop outlives us (C1.25)
  driver_.reset();  // before the uploader it drives
  producer_.reset();
  uploader_.reset();
}

int64_t Recorder::utc_now() {
  if (config_.utc_now_ms) return config_.utc_now_ms();
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void Recorder::emit(Event e) {
  if (on_event_) on_event_(e);
}

int Recorder::add_video_track(const VideoTrack& track, std::string* error) {
  auto bad = [&](const std::string& why) {
    if (error) *error = why;
    return -1;
  };
  if (run_ != Run::idle) return bad("tracks are added before start()");
  // Known now, not at the first keyframe: the manifests state the bitrate (DASH @bandwidth, HLS BANDWIDTH).
  if (track.bitrate == 0) return bad("track " + track.name + ": the encoder's bitrate is needed (the manifests state it)");
  tracks_.push_back(Track{track, false, 0, false});
  dropping_.push_back(false);
  return int(tracks_.size() - 1);
}

bool Recorder::start(std::string* error) {
  auto bad = [&](const std::string& why) {
    if (error) *error = why;
    return false;
  };
  if (run_ != Run::idle) return bad("already started");
  if (tracks_.empty()) return bad("no track");
  upload::UploaderConfig uc = config_.upload;
  std::string why;
  if (!upload::parse_url(config_.url, &uc.endpoint, &why)) return bad(config_.url + ": " + why);
  if (!config_.producer) {
    std::string verdict;
    if (!ingest::IngestSession::validate(config_.ingest, &verdict)) return bad(verdict);
    config_.producer = ingest::session_producer(config_.ingest, config_.clip_folders);
  }
  upload::UploaderEvents ev;
  ev.on_state = [this](upload::State s, const std::string& w) {
    emit(Event{EventType::connection, "", 0, 0, 0, std::string(upload::state_name(s)) + (w.empty() ? "" : ": " + w)});
  };
  ev.on_answer = [this](const std::string& p, int status, int attempt) {
    if (status / 100 == 2) missing_.erase(p);
    emit(Event{EventType::uploaded, p, status, attempt, 0, ""});
  };
  ev.on_lost = [this](const std::string& p, const std::string& w) {
    lost_++;
    missing_.insert(p);
    emit(Event{EventType::lost, p, 0, 0, 0, w});
    // Not from inside the uploader (it may be in a call FROM the producer): next, on the loop —
    // unless we are destroyed by then (a shared loop outlives us: `alive_`).
    const uint64_t aborts = aborts_;
    std::weak_ptr<bool> alive = alive_;
    loop_->post([this, p, aborts, alive] {
      if (alive.lock() && aborts == aborts_) replace_lost(p);
    });
  };
  ev.on_failed = [this](const std::string& w) { fail("upload: " + w); };
  uploader_ = std::make_unique<upload::Uploader>(uc, ev);
  driver_ = std::make_unique<upload::SocketDriver>(*loop_, *uploader_);
  run_ = Run::armed;
  if (own_loop_) {
    EventLoop* loop = loop_;
    thread_ = platform::start_thread("recorder", config_.stack_bytes, config_.priority, [loop] { loop->run(); }, config_.core);
  }
  // The uploader's backlog for stats(), once a second on the recorder's thread — not only while
  // frames come (between clips none do: the number went stale, C1.24a). Never read from another thread.
  loop_->post([this] {
    refresh_ = [this] {
      if (uploader_) {
        backlog_ = uploader_->kept_bytes(), pending_ = uploader_->pending();
        size_t queued;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          queued = queued_bytes_;
        }
        memory_ = queued + uploader_->memory_bytes();
        if (uploader_->idle()) finished_.clear();  // nothing of theirs can be lost any more
      }
      if (run_ != Run::stopped && run_ != Run::failed) refresh_timer_ = loop_->add_timer(1000, refresh_);
    };
    refresh_();
  });
  if (config_.continuous) begin_clip(kNoEnd);
  return true;
}

// ---------------------------------------------------------------------------
// Any thread
// ---------------------------------------------------------------------------

bool Recorder::push_frame(size_t track, const uint8_t* data, size_t size, int64_t capture_us, bool keyframe, int64_t index) {
  // No clip pending or running: not taken — no copy, no work.
  if (run_ != Run::armed || !wanted_ || track >= tracks_.size()) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (dropping_[track]) {
    if (!keyframe) {
      dropped_queue_++;
      return false;
    }
    dropping_[track] = false;  // a keyframe: decodable again
  }
  if (queued_bytes_ + size > config_.frame_queue_bytes) {
    dropping_[track] = true;
    dropped_queue_++;
    return false;
  }
  queue_.push_back(Frame{track, Bytes(data, data + size), capture_us, keyframe, index});
  queued_bytes_ += size;
  if (!wake_posted_) {
    wake_posted_ = true;
    loop_->post([this] { drain(); });
  }
  return true;
}

bool Recorder::begin_clip(int64_t length_ms, uint64_t tag) {
  if (run_ != Run::armed) return false;
  wanted_ = true;  // at once: the keyframe the app makes for this clip must not be refused
  loop_->post([this, length_ms, tag] { on_begin(length_ms, tag); });
  return true;
}

void Recorder::extend_clip(int64_t length_ms) {
  loop_->post([this, length_ms] { on_extend(length_ms); });
}

void Recorder::end_clip() {
  loop_->post([this] { on_end(); });
}

void Recorder::abort_clip() {
  loop_->post([this] { on_abort(); });
}

void Recorder::set_upload_rate(uint64_t bps) {
  loop_->post([this, bps] {
    if (driver_) driver_->set_rate(bps);
  });
}

// ---------------------------------------------------------------------------
// The recorder's thread: clips
// ---------------------------------------------------------------------------

void Recorder::on_begin(int64_t length_ms, uint64_t tag) {
  if (run_ != Run::armed) return;
  const int64_t length_us = length_ms == kNoEnd ? kNoEnd : length_ms * 1000;
  if (clip_ == Clip::active) {
    // A trigger during a clip: it goes on until at least length_ms from now (the latest frame).
    if (clip_length_us_ != kNoEnd)
      clip_length_us_ = length_us == kNoEnd ? kNoEnd : std::max(clip_length_us_, last_capture_us_ - first_capture_us_ + length_us);
    return on_extend(clip_length_us_ == kNoEnd ? kNoEnd : clip_length_us_ / 1000);
  }
  wanted_ = true;
  clip_length_us_ = length_us;
  pending_tag_ = tag;
  if (clip_ == Clip::pending) return;  // still waiting for its keyframe: only the length (and tag) changed
  clip_ = Clip::pending;
  clip_requested_ms_ = EventLoop::now_ms();
  if (config_.on_keyframe_needed) config_.on_keyframe_needed();
}

void Recorder::on_extend(int64_t length_ms) {
  if (clip_ == Clip::none) return;
  clip_length_us_ = length_ms == kNoEnd ? kNoEnd : length_ms * 1000;
  if (clip_ != Clip::active) return;
  // A grid point skipped because the clip was to end there, now inside it and still ahead: ask now.
  if (skipped_keyframe_us_ >= 0 && (clip_length_us_ == kNoEnd || skipped_keyframe_us_ < clip_length_us_)) {
    if (last_capture_us_ - first_capture_us_ < skipped_keyframe_us_ && config_.on_keyframe_needed) config_.on_keyframe_needed();
    skipped_keyframe_us_ = -1;
  }
  // The clock's backstop: a clip with a length ends a little after it even if frames stop coming.
  if (clip_timer_) loop_->cancel_timer(clip_timer_);
  clip_timer_ = 0;
  if (clip_length_us_ == kNoEnd) return;
  const int64_t left_ms = (clip_length_us_ - (last_capture_us_ - first_capture_us_)) / 1000 + config_.clip_grace_ms;
  const uint64_t clip = clips_;
  clip_timer_ = loop_->add_timer(std::max<int64_t>(0, left_ms), [this, clip] {
    clip_timer_ = 0;
    if (clip_ == Clip::active && clips_ == clip) finish_clip(end_of_last_frame(), "no frames came: ended by the clock");
  });
}

void Recorder::on_end() {
  if (clip_ == Clip::pending) {
    clip_ = Clip::none;
    wanted_ = false;
    emit(Event{EventType::clip_ended, "", 0, 0, 0, "cancelled before its keyframe came", pending_tag_});
  } else if (clip_ == Clip::active) {
    finish_clip(end_of_last_frame(), "ended");
  }
}

void Recorder::on_abort() {
  if (run_ != Run::armed && run_ != Run::stopping) return;
  // 1. Nothing more is taken; frames waiting in the queue go.
  if (clip_timer_) loop_->cancel_timer(clip_timer_);
  clip_timer_ = 0;
  wanted_ = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    queued_bytes_ = 0;
  }
  // 2. "Remove any queued items for upload ... terminate any media content uploads currently in
  // progress by using the HTTP/2 stream cancel process" (Matter, SetTransportStatus Inactive).
  aborts_++;
  const std::vector<std::string> cancelled = uploader_->cancel_all();
  for (const std::string& p : cancelled) missing_.insert(p);
  finished_.clear();  // earlier clips: nothing of theirs is waiting any more
  const Clip was = clip_;
  clip_ = Clip::none;
  if (was == Clip::pending) {
    emit(Event{EventType::clip_ended, "", 0, 0, clips_, "cancelled before its keyframe came (aborted)", pending_tag_});
  } else if (was == Clip::active) {
    // 3. "Container specific session closing uploads": only what the receiver has.
    size_t kept = 0;
    std::string error;
    const bool ok = producer_->abort([this](const std::string& p) { return missing_.count(p) == 0; },
                                     utc_now(), &kept, &error);
    report();
    producer_.reset();
    emit(Event{EventType::clip_ended, "", 0, 0, clips_,
               "aborted: " + std::to_string(kept) + " segments kept, " + std::to_string(cancelled.size()) +
                   " uploads cancelled",
               clip_tag_});
    if (!ok) emit(Event{EventType::problem, "", 0, 0, 0, "abort: " + error});
  } else if (!cancelled.empty()) {
    emit(Event{EventType::problem, "", 0, 0, 0,
               "aborted between clips: " + std::to_string(cancelled.size()) + " uploads of the last clip cancelled"});
  }
  if (driver_) driver_->poke();
}

bool Recorder::open_clip(int64_t capture_us, std::string* error) {
  std::vector<ingest::TrackConfig> configs;
  for (const Track& t : tracks_) {
    if (t.config.sps.empty() || t.config.pps.empty()) {
      *error = "no SPS/PPS for track " + t.config.name + " yet";
      return false;
    }
    ingest::TrackConfig c;
    c.id = t.config.name;
    c.video.sps = t.config.sps;
    c.video.pps = t.config.pps;
    c.bandwidth = t.config.bitrate;
    c.frame_rate_milli = t.config.fps_milli;
    c.keyframe_interval_ms = t.config.keyframe_interval_ms;
    configs.push_back(c);
  }
  producer_ = config_.producer(configs, *uploader_, clips_ + 1, error);
  if (!producer_) return false;
  missing_.clear();
  uploader_->set_rules(producer_->upload_rules());  // the protocol's rules for resending
  first_capture_us_ = capture_us;
  last_capture_us_ = capture_us;
  next_keyframe_us_ = config_.keyframe_every_ms * 1000;
  skipped_keyframe_us_ = -1;
  utc0_ = utc_now();
  problems_seen_ = 0;
  for (Track& t : tracks_) t.keyed = false, t.any = false, t.last_decode = 0, t.last_index = -1;
  if (!producer_->start(0, utc0_, error)) return false;
  clips_++;
  clip_ = Clip::active;
  clip_tag_ = pending_tag_;
  const int64_t waited = EventLoop::now_ms() - clip_requested_ms_;
  emit(Event{EventType::clip_started, "", 0, 0, clips_, "its keyframe came " + std::to_string(waited) + " ms after the request",
             clip_tag_});
  on_extend(clip_length_us_ == kNoEnd ? kNoEnd : clip_length_us_ / 1000);  // the clock's backstop
  return true;
}

uint64_t Recorder::end_of_last_frame() const {
  uint64_t end = 0;
  for (const Track& t : tracks_) {
    const uint64_t frame = t.config.fps_milli ? uint64_t(90000) * 1000 / t.config.fps_milli : 3000;
    if (t.any) end = std::max(end, t.last_decode + frame);
  }
  return end;
}

void Recorder::finish_clip(uint64_t end_decode, const std::string& reason) {
  if (clip_timer_) loop_->cancel_timer(clip_timer_);
  clip_timer_ = 0;
  std::string error;
  const bool ok = producer_->finish(end_decode, utc0_ + int64_t(end_decode / 90), &error);
  report();
  finished_.push_back(std::move(producer_));  // until its uploads are done (replace_lost)
  if (finished_.size() > 2) finished_.pop_front();
  clip_ = Clip::none;
  wanted_ = false;
  emit(Event{EventType::clip_ended, "", 0, 0, clips_, reason, clip_tag_});
  if (!ok) fail(error);
  if (driver_) driver_->poke();
}

// ---------------------------------------------------------------------------
// The recorder's thread: frames
// ---------------------------------------------------------------------------

void Recorder::drain() {
  std::deque<Frame> frames;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    frames.swap(queue_);
    queued_bytes_ = 0;
    wake_posted_ = false;
  }
  for (Frame& f : frames) process(f);
  report();
  if (driver_) driver_->poke();
}

void Recorder::process(Frame& f) {
  if (run_ != Run::armed || clip_ == Clip::none) return;
  Track& t = tracks_[f.track];
  Bytes sample;
  mp4::FrameNals found;
  if (!mp4::annex_b_to_sample(f.data.data(), f.data.size(), sample, &found)) return;
  if (!found.sps.empty()) t.config.sps = found.sps;
  if (!found.pps.empty()) t.config.pps = found.pps;
  if (!found.picture) return;  // parameter sets alone: kept above
  const bool key = f.keyframe || found.keyframe;
  if (clip_ == Clip::pending) {
    // The clip begins at the next keyframe of track 0 (the one asked for, or the encoder's own).
    if (f.track != 0 || !key) {
      dropped_waiting_++;
      return;
    }
    std::string error;
    if (!open_clip(f.capture_us, &error)) {
      producer_.reset();
      if (error.rfind("no SPS/PPS", 0) == 0) {
        dropped_waiting_++;
        return;
      }
      return fail(error);
    }
  }
  if (!t.keyed && !key) {
    dropped_waiting_++;  // another track, before its first keyframe in this clip
    return;
  }
  t.keyed = true;
  if (f.capture_us < first_capture_us_) {
    dropped_waiting_++;
    return;
  }
  const int64_t since = f.capture_us - first_capture_us_;
  if (clip_length_us_ != kNoEnd && since >= clip_length_us_) {
    // Its length is reached: this frame is the first one past it.
    return finish_clip(uint64_t(clip_length_us_) * 9 / 100, "its length");
  }
  const uint64_t decode = uint64_t(since) * 9 / 100;  // µs → 90 kHz
  // Late, not lost: the source's counter says this frame follows the last one directly. A jump in
  // its time is then a long frame interval (the previous frame lasts longer) — not a gap to fill,
  // and no reason to drop the frames after it. Its real time is kept.
  const bool contiguous = f.index >= 0 && t.last_index >= 0 && f.index == t.last_index + 1;
  const uint64_t frame_ticks = t.config.fps_milli ? uint64_t(90000) * 1000 / t.config.fps_milli : 0;
  if (contiguous && t.any && frame_ticks && decode > t.last_decode + 2 * frame_ticks) late_++;
  if (t.any && decode <= t.last_decode) {
    dropped_waiting_++;  // a capture time that does not move forward cannot be a new frame
    return;
  }
  std::string error;
  if (!producer_->push(f.track, sample.data(), sample.size(), decode, key, utc0_ + since / 1000, &error, contiguous))
    return fail(error);
  t.last_decode = decode;
  t.last_index = f.index;
  t.any = true;
  last_capture_us_ = std::max(last_capture_us_, f.capture_us);
  frames_++;
  // C1.25c: the next segment should start on its grid point — ask for its keyframe now, a little
  // ahead (none for a grid point the clip ends before).
  const int64_t lead_us = std::min(config_.keyframe_lead_ms, config_.keyframe_every_ms / 20) * 1000;
  if (config_.keyframe_every_ms > 0 && f.track == 0 && since + lead_us >= next_keyframe_us_) {
    const int64_t at = next_keyframe_us_;
    while (next_keyframe_us_ <= since + lead_us) next_keyframe_us_ += config_.keyframe_every_ms * 1000;
    if (clip_length_us_ != kNoEnd && at >= clip_length_us_) skipped_keyframe_us_ = at;  // asked for if the clip grows past it
    else if (config_.on_keyframe_needed) config_.on_keyframe_needed();
  }
}

void Recorder::replace_lost(const std::string& path) {
  std::string why = "no producer of this clip any more";
  bool done = false;
  if (producer_) done = producer_->replace_lost(path, &why);
  for (auto it = finished_.rbegin(); !done && it != finished_.rend(); ++it) done = (*it)->replace_lost(path, &why);
  if (done) replaced_++;
  emit(Event{EventType::problem, path, 0, 0, 0,
             done ? "replaced by filler (a still picture, brand slat): the manifests stay right"
                  : "not replaced, a gap players may stall on: " + why});
  if (driver_) driver_->poke();
}

void Recorder::report() {
  if (uploader_) {  // for stats(), from any thread
    backlog_ = uploader_->kept_bytes();
    pending_ = uploader_->pending();
  }
  if (producer_) {
    const auto& p = producer_->problems();
    for (; problems_seen_ < p.size(); problems_seen_++) emit(Event{EventType::problem, "", 0, 0, 0, p[problems_seen_]});
  }
  uint64_t drops;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    drops = dropped_queue_;
  }
  if (drops > reported_drops_) {
    emit(Event{EventType::dropped, "", 0, 0, drops - reported_drops_, "the frame queue was full: dropped until the next keyframe"});
    reported_drops_ = drops;
  }
}

// ---------------------------------------------------------------------------
// Stopping and failing
// ---------------------------------------------------------------------------

bool Recorder::stop(int64_t wait_ms) {
  if (run_ == Run::idle) return false;
  if (!own_loop_) {
    // Queued like everything else: a begin_clip() or frames posted before stop() come first.
    loop_->post([this, wait_ms] { begin_stop(wait_ms); });
    return true;
  }
  {
    std::lock_guard<std::mutex> lock(stopped_mutex_);
    stopped_flag_ = false;
  }
  loop_->post([this, wait_ms] { begin_stop(wait_ms); });
  std::unique_lock<std::mutex> lock(stopped_mutex_);
  return stopped_cv_.wait_for(lock, std::chrono::milliseconds(wait_ms + 1000), [this] { return stopped_flag_; });
}

void Recorder::begin_stop(int64_t wait_ms) {
  if (run_ == Run::armed) {
    drain();  // what is queued still counts
    on_end();
    report();
  }
  if (run_ == Run::failed || !uploader_) return finish_stop();
  run_ = Run::stopping;
  wanted_ = false;
  driver_->poke();
  stop_deadline_ = EventLoop::now_ms() + wait_ms;
  // Wait for the uploads: every 20 ms, until the uploader is idle (or failed), or the time is up.
  stop_check_ = [this] {
    stop_timer_ = 0;
    driver_->poke();
    if (uploader_->idle() || run_ == Run::failed || EventLoop::now_ms() >= stop_deadline_) return finish_stop();
    stop_timer_ = loop_->add_timer(20, stop_check_);
  };
  stop_check_();
}

void Recorder::finish_stop() {
  // Also reached from fail() while the check above waits: its timer goes too. After `stopped` the
  // owner may destroy us at once (LocalRecorders does) — nothing of ours may be left on the loop.
  if (stop_timer_) loop_->cancel_timer(stop_timer_);
  stop_timer_ = 0;
  if (run_ != Run::failed) run_ = Run::stopped;
  wanted_ = false;
  std::string left = uploader_ && !uploader_->idle() ? std::to_string(uploader_->pending()) + " uploads unfinished" : "";
  emit(Event{EventType::stopped, "", 0, 0, 0, left});
  std::lock_guard<std::mutex> lock(stopped_mutex_);
  stopped_flag_ = true;
  stopped_cv_.notify_all();
}

void Recorder::fail(const std::string& why) {
  if (run_ == Run::failed) return;
  const bool stopping = run_ == Run::stopping;
  run_ = Run::failed;
  wanted_ = false;
  if (clip_timer_) loop_->cancel_timer(clip_timer_);
  clip_timer_ = 0;
  emit(Event{EventType::failed, "", 0, 0, 0, why});
  if (stopping) finish_stop();
}

Recorder::Stats Recorder::stats() const {
  Stats s;
  s.frames = frames_;
  s.clips = clips_;
  s.dropped_waiting = dropped_waiting_;
  s.lost = lost_;
  s.late_frames = late_;
  s.replaced = replaced_;
  s.memory_bytes = memory_;
  s.backlog_bytes = backlog_;
  s.pending_uploads = pending_;
  std::lock_guard<std::mutex> lock(mutex_);
  s.dropped_queue = dropped_queue_;
  return s;
}

}  // namespace wr::recorder
