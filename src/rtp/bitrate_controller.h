// rtp/bitrate_controller.h — turn the encoder down when the path cannot
// carry the video, and back up when it can (Step 39b).
//
// THE PROBLEM. The camera encodes at a fixed 4 Mbit/s (1080p25). On the
// P4 + C5 board two viewers ask ~8 Mbit/s plus resends; the link to the
// Wi-Fi chip carries less. Whatever we do with the surplus is bad:
//   - drop it (Step 39 before the backoff): the picture breaks up;
//   - queue it (the backoff without a bound): the picture runs late;
//   - send it anyway: the Wi-Fi chip drops it.
// The only real fix is to MAKE less: tell the encoder a lower bitrate. The
// picture gets softer, but it stays whole and live.
//
// THE SIGNALS (once a second):
//   - our own link (fast, local): the link REFUSED packets — the pacer found
//     it busy in more than a quarter of its 5 ms rounds, or dropped packets
//     that waited too long on it. That is "overuse" in GCC's words: we send
//     more than the link takes.
//     NOT the length of the pacer's queue: the first version cut whenever
//     the oldest packet had waited > 200 ms, and a two-viewer keyframe
//     alone queues ~300 ms at the pacing rate. Worse, the pacing rate then
//     followed the bitrate down; the encoder needs a moment to produce less,
//     so the slower pacer queued MORE, the next tick cut again — on the
//     board 4 -> 1 Mbit/s in nine seconds with "0 packets dropped" on every
//     line. Our own queue is our own doing; only the link's refusals say the
//     LINK is full. (The pacing rate stays where it is: LocalStreamer.)
//   - our own sending (the second time): the pacer's oldest packet has waited
//     > 500 ms. A two-viewer keyframe drains in ~300 ms, so this is not a
//     keyframe: we produce more than we can SEND. Seen on the board when the
//     room light changed: a brighter, more detailed scene made the encoder
//     fill its 4 Mbit/s for both viewers, our loop sent only ~4.5 Mbit/s
//     (SRTP + lwIP + SDIO per packet), the link never refused, and ~2 MB
//     waited in the pacer: seconds behind live, and no cut. (Without the
//     pacing rate following the bitrate, this cannot spiral: a cut makes the
//     queue drain.) Packets older than 500 ms are dropped by the pacer
//     (Pacer::Config::max_delay_ms), and those drops count as overuse too.
//   - the viewers' reports (RTCP RR, RFC 3550 §6.4.1): fraction lost over
//     their last interval. One encoder feeds every viewer, so the WORST
//     viewer decides (a second quality would need simulcast, Phase B6).
//
// THE RULES — the shape of Google Congestion Control (GCC, the algorithm
// behind Chrome's sender; draft-ietf-rmcat-gcc §5–6), much simplified:
//
//   our link overused         -> bitrate x 0.85        (GCC: 0.85 x what got through)
//   worst loss > 10 %         -> bitrate x (1 - loss/2) (GCC's loss-based controller)
//   worst loss < 2 %, link ok -> bitrate x 1.05        (+5 % a second, probing upward)
//   otherwise                 -> hold
//
// Cut fast, grow slowly ("AIMD"-like): an overloaded link hurts at once, a
// little spare bandwidth costs nothing. After any decrease we HOLD for
// `hold_after_decrease_ms` (2 s): the encoder needs a moment to reach the new
// rate (its rate control works over a GOP), and the queues need to drain;
// growing at once would fill them again — the oscillation every congestion
// controller has to damp.
//
// What GCC has and this does not (Phase B1): the DELAY-based part, which
// sees a queue building anywhere on the path from the arrival times of
// packets at the viewer (transport-wide-cc feedback). Ours only sees our own
// queue and the viewers' losses.
//
// Pure logic, no clock or timers: the streamer calls update() every second
// with the signals and the time (tests drive it by hand).

#pragma once

#include <cstdint>
#include <string>

namespace wr::rtp {

class BitrateController {
 public:
  struct Config {
    uint32_t min_bps = 500'000;     // below this 1080p is mush: the floor
    uint32_t max_bps = 4'000'000;   // what the encoder was set up for: the ceiling and the start
    int64_t hold_after_decrease_ms = 2000;
    uint64_t overuse_busy = 50;      // link refusals per update (of ~200 rounds a second): overuse
    int64_t overuse_queue_ms = 500;  // the pacer's oldest packet waited longer: we cannot send it all
    double decrease_factor = 0.85;   // on overuse of our link
    double increase_factor = 1.05;   // per update while clean
    double high_loss = 0.10;         // above: cut by half the loss
    double low_loss = 0.02;          // below (and no overuse): grow
  };
  // What happened since the last update.
  struct Signals {
    double worst_loss = -1;      // 0..1, the worst viewer's report; -1: no fresh report
    int64_t queue_ms = 0;        // how long the pacer's oldest packet has waited now
    uint64_t link_busy = 0;      // rounds in which the link refused a packet (ENOBUFS)
    uint64_t link_drops = 0;     // packets the pacer dropped (too old on a busy link)
  };
  struct Decision {
    bool changed = false;
    uint32_t bps = 0;   // the bitrate from now on
    std::string why;    // for the log: what made us change (or hold)
  };

  explicit BitrateController(const Config& config) : cfg_(config), bps_(config.max_bps) {}

  Decision update(int64_t now_ms, const Signals& s);
  uint32_t bitrate() const { return bps_; }
  const Config& config() const { return cfg_; }

 private:
  Config cfg_;
  uint32_t bps_;
  int64_t last_decrease_ms_ = -1;
};

}  // namespace wr::rtp
