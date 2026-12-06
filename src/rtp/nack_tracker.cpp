// rtp/nack_tracker.cpp — see nack_tracker.h. Step 34.

#include "rtp/nack_tracker.h"

#include "rtp/rtp.h"

namespace wr::rtp {

void NackTracker::on_packet(uint16_t seq, int64_t now_ms) {
  if (!have_) {
    have_ = true;
    highest_ = seq;
    return;
  }
  if (seq_newer(seq, highest_)) {
    uint16_t gap = uint16_t(seq - highest_ - 1);
    if (gap > cfg_.max_missing) {
      missing_.clear();  // not loss we can repair: start again from here
    } else {
      for (uint16_t s = uint16_t(highest_ + 1); s != seq; s++) missing_[s] = Missing{now_ms};
    }
    highest_ = seq;
    return;
  }
  // Older than the highest: a late or resent packet we may have been waiting for.
  if (missing_.erase(seq)) recovered_++;
}

std::vector<uint16_t> NackTracker::due(int64_t now_ms, int64_t rtt_ms) {
  std::vector<uint16_t> out;
  for (auto it = missing_.begin(); it != missing_.end();) {
    Missing& m = it->second;
    if (m.tries >= cfg_.max_tries || now_ms - m.since_ms > cfg_.max_age_ms) {
      gave_up_++;
      it = missing_.erase(it);
      continue;
    }
    if (m.asked_ms < 0 || now_ms - m.asked_ms >= (rtt_ms > 5 ? rtt_ms : 5)) {
      out.push_back(it->first);
      m.asked_ms = now_ms;
      m.tries++;
    }
    ++it;
  }
  // std::map orders 65535 before 0: put the numbers in sending order across a wrap.
  for (size_t i = 1; i < out.size(); i++)
    if (uint16_t(out[i] - out[i - 1]) > 0x8000) {
      std::vector<uint16_t> r(out.begin() + long(i), out.end());
      r.insert(r.end(), out.begin(), out.begin() + long(i));
      out.swap(r);
      break;
    }
  return out;
}

}  // namespace wr::rtp
