// rtp/packet_history.cpp — see packet_history.h. Step 34.

#include "rtp/packet_history.h"

namespace wr::rtp {

const char* PacketHistory::verdict_name(Verdict v) {
  switch (v) {
    case Verdict::Resend: return "resent";
    case Verdict::NotFound: return "not in the history (too old, or not sent yet)";
    case Verdict::TooSoon: return "already resent less than an RTT ago";
    case Verdict::RateLimited: return "over the resend budget";
  }
  return "?";
}

void PacketHistory::evict(int64_t now_ms) {
  while (!entries_.empty() && (now_ms - entries_.front().sent_ms > cfg_.max_age_ms || bytes_ > cfg_.max_bytes)) {
    bytes_ -= entries_.front().data.size();
    entries_.pop_front();
  }
}

void PacketHistory::store(uint16_t seq, const uint8_t* packet, size_t len, int64_t now_ms) {
  // The deque holds CONSECUTIVE numbers, so a lookup is one subtraction.
  // A packet that never got here (Step 36: on the P4, encryption failed for
  // want of memory, so there was nothing to store) leaves a small gap: it is
  // filled with empty entries, which a NACK finds as "not here". The first
  // version started the history afresh on ANY gap — one failed packet threw
  // away everything a NACK could have asked for. Only a real jump (a sender
  // that restarted its numbers) or a step backwards starts afresh.
  if (!entries_.empty()) {
    uint16_t gap = uint16_t(seq - entries_.back().seq - 1);
    if (gap > 0 && gap <= kMaxGap) {
      for (uint16_t s = uint16_t(entries_.back().seq + 1); s != seq; s++) entries_.push_back({s, Bytes(), now_ms});
    } else if (gap != 0) {
      entries_.clear();
      bytes_ = 0;
    }
  }
  entries_.push_back({seq, Bytes(packet, packet + len), now_ms});
  bytes_ += len;
  evict(now_ms);
  if (bytes_ > counters_.peak_bytes) counters_.peak_bytes = bytes_;
  if (entries_.size() > counters_.peak_packets) counters_.peak_packets = entries_.size();
}

PacketHistory::Verdict PacketHistory::request(uint16_t seq, int64_t rtt_ms, int64_t now_ms, const Bytes** packet) {
  counters_.requested++;
  evict(now_ms);
  // Its place: how far after the oldest (16-bit arithmetic, across the wrap).
  size_t at = entries_.empty() ? 0 : uint16_t(seq - entries_.front().seq);
  if (entries_.empty() || at >= entries_.size()) {
    counters_.not_found++;
    return Verdict::NotFound;
  }
  Entry& e = entries_[at];
  if (e.data.empty()) {  // a gap: the packet was never stored
    counters_.not_found++;
    return Verdict::NotFound;
  }
  if (e.resends > 0 && now_ms - e.resent_ms < (rtt_ms > 0 ? rtt_ms : 0)) {
    counters_.too_soon++;
    return Verdict::TooSoon;
  }
  if (cfg_.max_resend_bps > 0) {
    // Token bucket: refilled at max_resend_bps, holding at most 100 ms of it.
    const double per_ms = cfg_.max_resend_bps / 8000.0;
    if (budget_ms_ < 0) budget_bytes_ = per_ms * 100;
    else budget_bytes_ += per_ms * double(now_ms - budget_ms_);
    budget_ms_ = now_ms;
    if (budget_bytes_ > per_ms * 100) budget_bytes_ = per_ms * 100;
    if (budget_bytes_ < double(e.data.size())) {
      counters_.rate_limited++;
      return Verdict::RateLimited;
    }
    budget_bytes_ -= double(e.data.size());
  }
  e.resends++;
  e.resent_ms = now_ms;
  counters_.resent++;
  counters_.resent_bytes += e.data.size();
  *packet = &e.data;
  return Verdict::Resend;
}

}  // namespace wr::rtp
