// rtp/keyframe_requests.cpp — see keyframe_requests.h. Step 33.

#include "rtp/keyframe_requests.h"

namespace wr::rtp {

KeyframeRequests::KeyframeRequests(EventLoop& loop, Config config, ForwardFn forward)
    : loop_(loop), cfg_(config), forward_(std::move(forward)) {}

KeyframeRequests::~KeyframeRequests() {
  if (deferred_) loop_.cancel_timer(timer_);
}

const char* KeyframeRequests::outcome_name(Outcome o) {
  switch (o) {
    case Outcome::Forwarded: return "keyframe requested from the source";
    case Outcome::Deferred: return "deferred to the end of the minimum interval";
    case Outcome::AlreadyComing: return "ignored: a keyframe is already on its way";
    case Outcome::Stale: return "ignored: sent before our last keyframe could have arrived";
  }
  return "?";
}

void KeyframeRequests::forward(int64_t now) {
  wanted_ = true;
  wanted_since_ms_ = now;
  have_forwarded_ = true;
  last_forwarded_ms_ = now;
  counters_.forwarded++;
  if (forward_) forward_();
}

KeyframeRequests::Outcome KeyframeRequests::request(int64_t rtt_ms) {
  const int64_t now = EventLoop::now_ms();
  counters_.requests++;

  // 1. Already coming: passed on, or waiting for its turn.
  if (wanted_ && now - wanted_since_ms_ >= cfg_.give_up_ms) {
    wanted_ = false;  // the source never answered: treat this one as new
    counters_.gave_up++;
  }
  if (wanted_ || deferred_) {
    counters_.already_coming++;
    return Outcome::AlreadyComing;
  }
  // 2. Stale: the viewer did not have our last keyframe yet when it asked.
  if (have_keyframe_ && now < keyframe_leaves_ms_ + (rtt_ms > 0 ? rtt_ms : 0)) {
    counters_.stale++;
    return Outcome::Stale;
  }
  // 3. Not too often: wait for the rest of the interval.
  if (have_forwarded_ && now - last_forwarded_ms_ < cfg_.min_interval_ms) {
    deferred_ = true;
    deferred_since_ms_ = now;
    counters_.deferred++;
    timer_ = loop_.add_timer(last_forwarded_ms_ + cfg_.min_interval_ms - now, [this] {
      deferred_ = false;
      // A keyframe left after the request came: it answers the request.
      if (have_keyframe_ && keyframe_sent_ms_ >= deferred_since_ms_) return;
      forward(EventLoop::now_ms());
    });
    return Outcome::Deferred;
  }
  forward(now);
  return Outcome::Forwarded;
}

void KeyframeRequests::keyframe_sent(int64_t leaves_in_ms) {
  const int64_t now = EventLoop::now_ms();
  counters_.keyframes++;
  if (wanted_) {
    int64_t r = now - wanted_since_ms_;
    counters_.last_response_ms = r;
    if (r > counters_.max_response_ms) counters_.max_response_ms = r;
  }
  wanted_ = false;
  have_keyframe_ = true;
  keyframe_sent_ms_ = now;
  keyframe_leaves_ms_ = now + (leaves_in_ms > 0 ? leaves_in_ms : 0);
}

}  // namespace wr::rtp
