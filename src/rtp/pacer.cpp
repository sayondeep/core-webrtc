// rtp/pacer.cpp — see pacer.h. Step 31; PacerGroup: Step 39.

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

// Step 39: a member of a group. Its own timer and budget stay unused: the
// group's process() decides when this queue may send.
Pacer::Pacer(PacerGroup& group, SendFn send) : loop_(group.loop_), group_(&group), cfg_(group.config()), send_(std::move(send)) {
  group_->join(this);
}

Pacer::~Pacer() {
  if (armed_) loop_.cancel_timer(timer_);
  if (group_) group_->leave(this);
}

void Pacer::count_drop() {
  dropped_++;
  if (group_) group_->dropped_++;
}

void Pacer::count_busy() {
  busy_++;
  if (group_) group_->busy_++;
}

uint32_t Pacer::rate() const { return group_ ? group_->rate() : cfg_.rate_bps; }

int64_t Pacer::drain_ms() const {
  const size_t bytes = group_ ? group_->queued_bytes() : queued_bytes_;
  const uint32_t r = rate();
  return r > 0 ? int64_t(uint64_t(bytes) * 8000 / r) : 0;
}

int64_t Pacer::oldest_wait_ms() const {
  return queue_.empty() ? 0 : EventLoop::now_ms() - queue_.front().queued_ms;
}

void Pacer::enqueue(const uint8_t* packet, size_t len, bool resend) {
  if (!cfg_.enabled) {
    // No pacing: straight out, the way Step 30b's packets would go.
    // (No queue to keep a packet in: a busy link loses it, as before Step 39.)
    Outcome r = send_(packet, len, resend);
    if (r.kind == Outcome::Sent) sent_++;
    else if (r.kind == Outcome::Busy) count_busy(), count_drop();
    else send_failures_++;
    count_sent(EventLoop::now_ms());
    return;
  }
  if (queued_bytes_ + len > cfg_.max_queue_bytes) {
    count_drop();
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
  if (group_) {
    group_->kick();  // the group decides (the same "no timer = look now" rule)
    return;
  }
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
  // Step 39b: unless we were BEHIND (packets waited all along): then the
  // round came late because the loop was busy, and that time is owed —
  // see budget_cap_ms().
  const double per_ms = rate / 8.0 / 1000.0;
  budget_bytes_ += per_ms * double(elapsed);
  const double cap = per_ms * budget_cap_ms(cfg_, backlogged_, elapsed);
  if (budget_bytes_ > cap) budget_bytes_ = cap;

  while (!queue_.empty() && budget_bytes_ > 0) {
    size_t n = send_front(now);
    if (n == 0) break;  // link busy: next round
    budget_bytes_ -= double(n);
  }
  backlogged_ = !queue_.empty();
  arm();
}

// Step 39b. How much time one round may spend. Idle (the queue was empty
// when the last round ended): one interval, so a pause between frames can
// never become a burst. Behind (packets were waiting): the whole time since
// the last round, up to 4 intervals. Before this, a busy loop (three
// viewers: packetizing, SRTP) ran the 5 ms timer every 8-10 ms, each round
// got 5 ms of budget, and the pacer sent at about HALF its rate: the queue
// hit its delay cap and packets were dropped with the link idle and the CPU
// at 73 % ("busy 0 times" on every bitrate cut).
double Pacer::budget_cap_ms(const Config& cfg, bool backlogged, int64_t elapsed) {
  double ms = double(cfg.interval_ms);
  if (backlogged && elapsed > cfg.interval_ms) ms = double(elapsed < 4 * cfg.interval_ms ? elapsed : 4 * cfg.interval_ms);
  return ms;
}

size_t Pacer::send_front(int64_t now) {
  // Step 39b: too late to be worth sending, whatever kept it: drop it.
  while (!queue_.empty() && now - queue_.front().queued_ms > cfg_.max_delay_ms) {
    Item& old = queue_.front();
    if (old.resend) resends_queued_--;
    queued_bytes_ -= old.data.size();
    queue_.pop_front();
    count_drop();
  }
  if (queue_.empty()) return 0;  // all of it was too old: nothing to send this round
  Item& it = queue_.front();
  int64_t waited = now - it.queued_ms;
  if (waited > max_wait_ms_) max_wait_ms_ = waited;
  Outcome r = send_(it.data.data(), it.data.size(), it.resend);
  if (r.kind == Outcome::Busy) {
    count_busy();
    // Step 39: the link is full. Keep the packet for the next round; drop
    // every packet at the head that has already waited too long (late video
    // is worse than lost video), so the queue cannot build up seconds.
    while (!queue_.empty() && now - queue_.front().queued_ms > cfg_.max_busy_wait_ms) {
      Item& old = queue_.front();
      if (old.resend) resends_queued_--;
      queued_bytes_ -= old.data.size();
      queue_.pop_front();
      count_drop();
    }
    return 0;
  } else if (r.kind == Outcome::Sent) {
    sent_++;
  } else {
    send_failures_++;
  }
  if (it.resend) resends_queued_--;
  const size_t size = it.data.size();
  queued_bytes_ -= size;
  queue_.pop_front();
  count_sent(now);
  return size;
}

// ---------------------------------------------------------------- PacerGroup (Step 39)

PacerGroup::PacerGroup(EventLoop& loop, const Pacer::Config& config) : loop_(loop), cfg_(config) {
  if (cfg_.interval_ms < 1) cfg_.interval_ms = 1;
  last_ms_ = EventLoop::now_ms();
  budget_bytes_ = cfg_.rate_bps / 8.0 / 1000.0 * double(cfg_.interval_ms);
}

PacerGroup::~PacerGroup() {
  if (armed_) loop_.cancel_timer(timer_);
  for (Pacer* p : members_) p->group_ = nullptr;  // a pacer outliving us must not call back
}

void PacerGroup::leave(Pacer* p) {
  for (size_t i = 0; i < members_.size(); i++) {
    if (members_[i] != p) continue;
    members_.erase(members_.begin() + long(i));
    if (next_ > i) next_--;  // the turn stays with the same member
    break;
  }
  if (next_ >= members_.size()) next_ = 0;
}

size_t PacerGroup::queued_bytes() const {
  size_t n = 0;
  for (const Pacer* p : members_) n += p->queued_bytes_;
  return n;
}

int64_t PacerGroup::oldest_wait_ms() const {
  int64_t oldest = 0;
  const int64_t now = EventLoop::now_ms();
  for (const Pacer* p : members_)
    if (!p->queue_.empty() && now - p->queue_.front().queued_ms > oldest) oldest = now - p->queue_.front().queued_ms;
  return oldest;
}

bool PacerGroup::any_queued() const {
  for (const Pacer* p : members_)
    if (!p->queue_.empty()) return true;
  return false;
}

void PacerGroup::kick() {
  if (!armed_) process();
}

void PacerGroup::arm() {
  if (armed_ || !any_queued()) return;
  armed_ = true;
  timer_ = loop_.add_timer(cfg_.interval_ms, [this] {
    armed_ = false;
    process();
  });
}

// The same leaky bucket as Pacer::process, over all members' queues: the
// rate rises if the oldest packet anywhere is about to wait too long, and
// the members take turns, one packet each, while the budget lasts.
void PacerGroup::process() {
  const int64_t now = EventLoop::now_ms();
  int64_t elapsed = now - last_ms_;
  last_ms_ = now;
  if (elapsed < 0) elapsed = 0;

  double rate = cfg_.rate_bps;
  int64_t oldest = -1;
  for (const Pacer* p : members_)
    if (!p->queue_.empty() && (oldest < 0 || p->queue_.front().queued_ms < oldest)) oldest = p->queue_.front().queued_ms;
  if (oldest >= 0) {
    int64_t left = cfg_.max_queue_ms - (now - oldest);
    if (left < cfg_.interval_ms) left = cfg_.interval_ms;
    double needed = double(queued_bytes()) * 8.0 * 1000.0 / double(left);
    if (needed > rate) rate = needed;
  }

  const double per_ms = rate / 8.0 / 1000.0;
  budget_bytes_ += per_ms * double(elapsed);
  const double cap = per_ms * Pacer::budget_cap_ms(cfg_, backlogged_, elapsed);  // as in Pacer::process
  if (budget_bytes_ > cap) budget_bytes_ = cap;

  // Round robin: `idle` counts the members in a row with nothing to send;
  // when it reaches the member count, every queue is empty.
  size_t idle = 0;
  while (budget_bytes_ > 0 && !members_.empty() && idle < members_.size()) {
    if (next_ >= members_.size()) next_ = 0;
    Pacer* p = members_[next_];
    next_ = (next_ + 1) % members_.size();
    if (p->queue_.empty()) {
      idle++;
      continue;
    }
    idle = 0;
    size_t n = p->send_front(now);
    if (n == 0) {
      // The link is busy for every member (they share it): next round, and
      // this member's packet goes first then (its turn is not lost).
      next_ = (next_ + members_.size() - 1) % members_.size();
      break;
    }
    budget_bytes_ -= double(n);
    if (now - window_start_ms_ >= cfg_.interval_ms) window_start_ms_ = now, window_count_ = 0;
    if (++window_count_ > max_burst_) max_burst_ = window_count_;
  }
  backlogged_ = any_queued();
  arm();
}

}  // namespace wr::rtp
