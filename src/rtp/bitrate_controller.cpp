// rtp/bitrate_controller.cpp — see bitrate_controller.h. Step 39b.

#include "rtp/bitrate_controller.h"

#include <cstdio>

namespace wr::rtp {

BitrateController::Decision BitrateController::update(int64_t now_ms, const Signals& s) {
  const uint32_t before = bps_;
  double next = bps_;
  char why[120];
  why[0] = 0;

  const bool link_full = s.link_drops > 0 || s.link_busy > cfg_.overuse_busy;
  const bool cannot_send = s.queue_ms > cfg_.overuse_queue_ms;
  if (link_full || cannot_send) {
    // We gave the path more than it took: cut at once.
    next = bps_ * cfg_.decrease_factor;
    std::snprintf(why, sizeof why, "%s (busy %llu times, %llu packets dropped, oldest queued %lld ms)",
                  link_full ? "our link is full" : "we cannot send it all", (unsigned long long)s.link_busy,
                  (unsigned long long)s.link_drops, (long long)s.queue_ms);
  } else if (s.worst_loss > cfg_.high_loss) {
    // The viewers lose much: the network beyond our link is overloaded.
    next = bps_ * (1.0 - s.worst_loss / 2);
    std::snprintf(why, sizeof why, "a viewer loses %.0f %%", s.worst_loss * 100);
  } else if (s.worst_loss >= 0 && s.worst_loss < cfg_.low_loss) {
    // Clean: probe upward, but not while the last cut is still settling.
    if (last_decrease_ms_ >= 0 && now_ms - last_decrease_ms_ < cfg_.hold_after_decrease_ms) {
      std::snprintf(why, sizeof why, "holding after the last cut");
    } else {
      next = bps_ * cfg_.increase_factor;
      std::snprintf(why, sizeof why, "clean (worst loss %.1f %%): up", s.worst_loss * 100);
    }
  } else {
    // 2-10 % loss, or no fresh report: hold. (Loss that NACK repairs is fine.)
    std::snprintf(why, sizeof why, s.worst_loss < 0 ? "no fresh report" : "some loss (%.0f %%): hold",
                  s.worst_loss * 100);
  }

  if (next < cfg_.min_bps) next = cfg_.min_bps;
  if (next > cfg_.max_bps) next = cfg_.max_bps;
  bps_ = uint32_t(next);
  if (bps_ < before) last_decrease_ms_ = now_ms;

  Decision d;
  d.changed = bps_ != before;
  d.bps = bps_;
  d.why = why;
  return d;
}

}  // namespace wr::rtp
