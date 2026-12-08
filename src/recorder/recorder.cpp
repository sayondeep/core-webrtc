// recorder.cpp — Step C1.20b: the recorder. See recorder.h.

#include "recorder/recorder.h"

#include <chrono>

#include "mp4/avc.h"
#include "platform/platform.h"
#include "upload/socket_driver.h"

namespace wr::recorder {

const char* event_name(EventType t) {
  switch (t) {
    case EventType::started: return "started";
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
    config_.producer = ingest::session_producer(config_.ingest);
  }
  upload::UploaderEvents ev;
  ev.on_state = [this](upload::State s, const std::string& w) {
    emit(Event{EventType::connection, "", 0, 0, 0, std::string(upload::state_name(s)) + (w.empty() ? "" : ": " + w)});
  };
  ev.on_answer = [this](const std::string& p, int status, int attempt) { emit(Event{EventType::uploaded, p, status, attempt, 0, ""}); };
  ev.on_lost = [this](const std::string& p, const std::string& w) {
    lost_++;
    emit(Event{EventType::lost, p, 0, 0, 0, w});
  };
  ev.on_failed = [this](const std::string& w) { fail("upload: " + w); };
  uploader_ = std::make_unique<upload::Uploader>(uc, ev);
  driver_ = std::make_unique<upload::SocketDriver>(*loop_, *uploader_);
  run_ = Run::armed;
  if (own_loop_) {
    EventLoop* loop = loop_;
    thread_ = platform::start_thread("recorder", config_.stack_bytes, config_.priority, [loop] { loop->run(); }, config_.core);
  }
  return true;
}

// ---------------------------------------------------------------------------
// push_frame: any thread
// ---------------------------------------------------------------------------

bool Recorder::push_frame(size_t track, const uint8_t* data, size_t size, int64_t capture_us, bool keyframe) {
  const Run r = run_;
  if ((r != Run::armed && r != Run::recording) || track >= tracks_.size()) return false;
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
  queue_.push_back(Frame{track, Bytes(data, data + size), capture_us, keyframe});
  queued_bytes_ += size;
  if (!wake_posted_) {
    wake_posted_ = true;
    loop_->post([this] { drain(); });
  }
  return true;
}

// ---------------------------------------------------------------------------
// The recorder's thread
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

bool Recorder::open(size_t track, int64_t capture_us, std::string* error) {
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
  (void)track;
  producer_ = config_.producer(configs, *uploader_, error);
  if (!producer_) return false;
  uploader_->set_rules(producer_->upload_rules());  // the protocol's rules for resending
  first_capture_us_ = capture_us;
  utc0_ = utc_now();
  if (!producer_->start(0, utc0_, error)) return false;
  run_ = Run::recording;
  emit(Event{EventType::started, "", 0, 0, 0, ""});
  return true;
}

void Recorder::process(Frame& f) {
  if (run_ != Run::armed && run_ != Run::recording) return;
  Track& t = tracks_[f.track];
  Bytes sample;
  mp4::FrameNals found;
  if (!mp4::annex_b_to_sample(f.data.data(), f.data.size(), sample, &found)) return;
  if (!found.sps.empty()) t.config.sps = found.sps;
  if (!found.pps.empty()) t.config.pps = found.pps;
  if (!found.picture) return;  // parameter sets alone: kept above
  const bool key = f.keyframe || found.keyframe;
  if (!t.keyed && !key) {
    dropped_waiting_++;
    return;
  }
  if (run_ == Run::armed) {
    // The recording begins with track 0's first keyframe, once every track's parameter sets are known.
    std::string error;
    if (f.track != 0) {
      dropped_waiting_++;
      return;
    }
    if (!open(f.track, f.capture_us, &error)) {
      if (error.rfind("no SPS/PPS", 0) == 0) {
        dropped_waiting_++;
        return;
      }
      return fail(error);
    }
  }
  t.keyed = true;
  if (f.capture_us < first_capture_us_) {
    dropped_waiting_++;
    return;
  }
  const int64_t since = f.capture_us - first_capture_us_;
  const uint64_t decode = uint64_t(since) * 9 / 100;  // µs → 90 kHz
  if (t.any && decode <= t.last_decode) {
    dropped_waiting_++;  // a capture time that does not move forward cannot be a new frame
    return;
  }
  std::string error;
  if (!producer_->push(f.track, sample.data(), sample.size(), decode, key, utc0_ + since / 1000, &error)) return fail(error);
  t.last_decode = decode;
  t.any = true;
  frames_++;
}

void Recorder::report() {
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

bool Recorder::stop(int64_t wait_ms) {
  const Run r = run_;
  if (r == Run::idle) return false;
  if (!own_loop_) {
    begin_stop(wait_ms);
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
  drain();  // what is queued still counts
  if (run_ == Run::recording && producer_) {
    // The end of the last frame: one frame duration after it (from the stated rate, else 1/30 s).
    uint64_t end = 0;
    for (const Track& t : tracks_) {
      const uint64_t frame = t.config.fps_milli ? uint64_t(90000) * 1000 / t.config.fps_milli : 3000;
      if (t.any) end = std::max(end, t.last_decode + frame);
    }
    std::string error;
    if (!producer_->finish(end, utc0_ + int64_t(end / 90), &error)) fail(error);
    report();
  }
  if (run_ == Run::failed || run_ == Run::armed || run_ == Run::idle) return finish_stop();
  run_ = Run::stopping;
  driver_->poke();
  stop_deadline_ = EventLoop::now_ms() + wait_ms;
  // Wait for the uploads: every 20 ms, until the uploader is idle (or failed), or the time is up.
  stop_check_ = [this] {
    driver_->poke();
    if (uploader_->idle() || run_ == Run::failed || EventLoop::now_ms() >= stop_deadline_) return finish_stop();
    loop_->add_timer(20, stop_check_);
  };
  stop_check_();
}

void Recorder::finish_stop() {
  if (run_ != Run::failed) run_ = Run::stopped;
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
  emit(Event{EventType::failed, "", 0, 0, 0, why});
  if (stopping) finish_stop();
}

Recorder::Stats Recorder::stats() const {
  Stats s;
  s.frames = frames_;
  s.dropped_waiting = dropped_waiting_;
  s.lost = lost_;
  std::lock_guard<std::mutex> lock(mutex_);
  s.dropped_queue = dropped_queue_;
  return s;
}

}  // namespace wr::recorder
