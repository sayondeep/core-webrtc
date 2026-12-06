// rtp/pacer.cpp — see pacer.h. Step 31.

#include "rtp/pacer.h"

#include <algorithm>

namespace wr::rtp {

Pacer::Pacer(EventLoop& loop, const Config& config, SendFn send) : loop_(loop), cfg_(config), send_(std::move(send)) {
  if (cfg_.interval_ms < 1) cfg_.interval_ms = 1;
  last_ms_ = EventLoop::now_ms();
  budget_bytes_ = cfg_.rate_bps / 8.0 / 1000.0 * double(cfg_.interval_ms);  // start with one interval's worth
}

// The burst the network sees: packets sent within one interval-long window
// (with or without pacing, so the two can be compared).
void Pacer::count_sent(int64_t now) {
  if (now - window_start_ms_ >= cfg_.interval_ms) {
    window_start_ms_ = now;
    window_count_ = 0;
  }
  if (++window_count_ > max_burst_) max_burst_ = window_count_;
}

Pacer::~Pacer() {
  if (armed_) loop_.cancel_timer(timer_);
}

int64_t Pacer::oldest_wait_ms() const {
  return queue_.empty() ? 0 : EventLoop::now_ms() - queue_.front().queued_ms;
}

void Pacer::enqueue(const uint8_t* packet, size_t len, bool resend) {
  if (!cfg_.enabled) {
    // No pacing: straight out, the way Step 30b's packets would go.
    if (send_(packet, len, resend)) sent_++;
    else send_failures_++;
    count_sent(EventLoop::now_ms());
    return;
  }
  if (queued_bytes_ + len > cfg_.max_queue_bytes) {
    dropped_++;
    return;
  }
  if (resend) {
    // After the resends already waiting, before every media packet.
    queue_.insert(queue_.begin() + long(resends_queued_), {Bytes(packet, packet + len), EventLoop::now_ms(), true});
    resends_queued_++;
  } else {
    queue_.push_back({Bytes(packet, packet + len), EventLoop::now_ms(), false});
  }
  queued_bytes_ += len;
  // No timer running = nothing is waiting: see at once what the budget allows.
  // (NOT a fresh budget: the sender hands over a frame packet by packet, each
  // into an empty queue, and a reset per packet would let the whole keyframe
  // through unpaced — the first version did exactly that. The budget grows
  // with time instead, capped at one interval, so after a pause the first
  // packets of a frame leave at once anyway.)
  if (!armed_) process();
}

void Pacer::arm() {
  if (armed_ || queue_.empty()) return;
  armed_ = true;
  timer_ = loop_.add_timer(cfg_.interval_ms, [this] {
    armed_ = false;
    process();
  });
}

void Pacer::process() {
  const int64_t now = EventLoop::now_ms();
  int64_t elapsed = now - last_ms_;
  last_ms_ = now;
  if (elapsed < 0) elapsed = 0;

  // The rate for this round: the configured one, or faster if the oldest
  // packet is about to wait too long — enough to empty the queue in the time left.
  double rate = cfg_.rate_bps;
  if (!queue_.empty()) {
    int64_t waited = now - queue_.front().queued_ms;
    int64_t left = cfg_.max_queue_ms - waited;
    if (left < cfg_.interval_ms) left = cfg_.interval_ms;
    double needed = queued_bytes_ * 8.0 * 1000.0 / double(left);
    if (needed > rate) rate = needed;
  }

  // Grow the budget for the time that passed, but never above one interval's
  // worth: a pause must not be saved up and spent as a burst afterwards.
  const double per_ms = rate / 8.0 / 1000.0;
  budget_bytes_ += per_ms * double(elapsed);
  const double cap = per_ms * double(cfg_.interval_ms);
  if (budget_bytes_ > cap) budget_bytes_ = cap;

  while (!queue_.empty() && budget_bytes_ > 0) {
    Item& it = queue_.front();
    int64_t waited = now - it.queued_ms;
    if (waited > max_wait_ms_) max_wait_ms_ = waited;
    if (send_(it.data.data(), it.data.size(), it.resend)) sent_++;
    else send_failures_++;
    if (it.resend) resends_queued_--;
    budget_bytes_ -= double(it.data.size());
    queued_bytes_ -= it.data.size();
    queue_.pop_front();
    count_sent(now);
  }
  arm();
}

}  // namespace wr::rtp
