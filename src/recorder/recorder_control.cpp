// recorder_control.cpp — Step C1.25a. See recorder_control.h.

#include "recorder/recorder_control.h"

#include "platform/platform.h"

namespace wr::recorder {

LocalRecorders::LocalRecorders(Options options) : options_(std::move(options)) {
  EventLoop* loop = &loop_;
  thread_ = platform::start_thread("recorders", options_.stack_bytes, options_.priority, [loop] { loop->run(); },
                                   options_.core);
}

LocalRecorders::~LocalRecorders() {
  loop_.post([this] { loop_.stop(); });
  if (thread_.joinable()) thread_.join();
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.clear();  // the loop no longer runs: nothing of theirs is called again
}

std::shared_ptr<LocalRecorders::Entry> LocalRecorders::find(Id id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = entries_.find(id);
  return it == entries_.end() ? nullptr : it->second;
}

void LocalRecorders::erase(Id id) {
  std::unique_ptr<Recorder> rec;  // destroyed after the lock is released: push_frame() must not wait for that
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = entries_.find(id);
  if (it == entries_.end()) return;
  rec = std::move(it->second->rec);
  entries_.erase(it);
}

void LocalRecorders::on_recorder_event(Id id, const std::shared_ptr<Entry>& entry, const Event& e) {
  {
    std::lock_guard<std::mutex> lock(entry->event_mutex);
    if (entry->on_event) entry->on_event(id, e);
  }
  // Closed and done: destroyed next, not from inside its own callback.
  if (e.type == EventType::stopped && entry->closing) loop_.post([this, id] { erase(id); });
}

RecorderControl::Id LocalRecorders::open(Recording recording, OnEvent on_event) {
  auto entry = std::make_shared<Entry>();
  entry->on_event = std::move(on_event);
  Id id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = next_id_++;
    entries_[id] = entry;
  }
  // Made on the loop's thread: a Recorder on a shared loop belongs to that thread.
  loop_.post([this, id, entry, recording = std::move(recording)]() mutable {
    RecorderConfig c = std::move(recording.config);
    c.loop = &loop_;
    c.continuous = false;
    if (!c.on_keyframe_needed) c.on_keyframe_needed = options_.on_keyframe_needed;
    auto rec = std::make_unique<Recorder>(std::move(c), [this, id, entry](const Event& e) { on_recorder_event(id, entry, e); });
    std::string why;
    bool ok = true;
    for (const VideoTrack& t : recording.tracks) ok = ok && rec->add_video_track(t, &why) >= 0;
    ok = ok && rec->start(&why);
    if (!ok) {
      on_recorder_event(id, entry, Event{EventType::failed, "", 0, 0, 0, why});
      return;  // no recorder: the calls that follow do nothing, close() removes the entry
    }
    std::lock_guard<std::mutex> lock(mutex_);
    entry->rec = std::move(rec);
  });
  return id;
}

// Posted, so that they stay in the order they were called in — also behind open().
void LocalRecorders::begin_clip(Id id, int64_t length_ms, uint64_t tag) {
  loop_.post([this, id, length_ms, tag] {
    auto e = find(id);
    if (e && e->rec && !e->closing) e->rec->begin_clip(length_ms, tag);
  });
}

void LocalRecorders::extend_clip(Id id, int64_t length_ms) {
  loop_.post([this, id, length_ms] {
    auto e = find(id);
    if (e && e->rec && !e->closing) e->rec->extend_clip(length_ms);
  });
}

void LocalRecorders::end_clip(Id id) {
  loop_.post([this, id] {
    auto e = find(id);
    if (e && e->rec && !e->closing) e->rec->end_clip();
  });
}

void LocalRecorders::abort_clip(Id id) {
  loop_.post([this, id] {
    auto e = find(id);
    if (e && e->rec && !e->closing) e->rec->abort_clip();
  });
}

void LocalRecorders::close(Id id, int64_t wait_ms) {
  auto entry = find(id);
  if (!entry) return;
  {
    std::lock_guard<std::mutex> lock(entry->event_mutex);  // waits for an event that is being delivered
    entry->on_event = nullptr;
  }
  loop_.post([this, id, entry, wait_ms] {
    if (entry->closing) return;
    entry->closing = true;
    // On a shared loop stop() only begins it; `stopped` follows (on_recorder_event), then erase().
    if (!entry->rec || !entry->rec->stop(wait_ms)) erase(id);
  });
}

bool LocalRecorders::push_frame(Id id, size_t track, const uint8_t* annex_b, size_t size, int64_t capture_us, bool keyframe,
                                int64_t index) {
  std::lock_guard<std::mutex> lock(mutex_);  // the recorder cannot be destroyed while it copies the frame
  auto it = entries_.find(id);
  if (it == entries_.end() || !it->second->rec) return false;
  return it->second->rec->push_frame(track, annex_b, size, capture_us, keyframe, index);
}

Recorder::Stats LocalRecorders::stats(Id id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = entries_.find(id);
  if (it == entries_.end() || !it->second->rec) return {};
  return it->second->rec->stats();
}

size_t LocalRecorders::count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

}  // namespace wr::recorder
