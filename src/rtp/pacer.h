// rtp/pacer.h — spread packets out in time instead of sending them in bursts (Step 31).
//
// Step 29 measured it: a 1080p keyframe is ~130 packets, all made at once.
// Sent at once, they arrive at the first router faster than its link can
// forward them; its queue overflows and drops the end of the burst — the end
// of the KEYFRAME, which ruins every frame until the next one. Wi-Fi suffers
// the same way: the access point's queue is short, and the P4's lwIP queues
// only a few packets per socket (Step 22's facts: 6 datagrams).
//
// A pacer holds the packets in a queue and lets them out at a set RATE, a
// little faster than the video's own bitrate, so the queue empties between
// frames but a burst is smoothed:
//
//   without pacing   |||||||||||||||                 |   |   |              (keyframe, P, P ...)
//   with pacing      | | | | | | | | | | | | | | |   |   |   |
//                    <-------- ~40 ms -------->
//
// HOW (a "leaky bucket", libwebrtc's IntervalBudget): every interval (5 ms)
// the budget grows by rate × interval; packets leave while the budget is
// positive (one packet may overdraw it). The budget never saves up more than
// one interval's worth, so an idle period cannot turn into a burst later.
//
// The rate: libwebrtc paces at 2.5 × the target bitrate ("pacing factor"):
// fast enough that a frame's packets are gone well before the next frame,
// slow enough to smooth a keyframe. Never let the queue grow without limit:
// if the oldest packet has waited `max_queue_ms`, the rate rises so the
// queue drains within that time (late video is worse than bursty video).
//
// Packets are COPIED in (the sender's buffer is reused for the next packet)
// and handed to `send` in order — except RESENDS (Step 34, after a NACK):
// they jump ahead of the media waiting in the queue (in order among
// themselves), because a frame on the viewer's side is waiting for them. With SRTP, PeerConnection::send_rtp encrypts
// as they leave, so sequence numbers and SRTP indexes stay in step.
//
// Step 39 — ONE BUDGET FOR SEVERAL VIEWERS (PacerGroup). Every viewer has
// its own pacer (its own queue, resends first, counters), but they all leave
// through the same Wi-Fi link. One encoder feeds them all, so a keyframe
// reaches every queue at the same moment; two pacers at 10 Mbit/s each then
// pour 20 Mbit/s into the link at once. Measured on the P4 + C5 board: the
// 64-packet queue to the C5 overflowed by hundreds of packets per keyframe.
//
//   separate:  viewer A  | | | | | | | |        10 Mbit/s
//              viewer B  | | | | | | | |        10 Mbit/s   -> 20 Mbit/s on the link
//   group:     A B A B A B A B A B A B A B A B  one budget  -> the group's rate
//
// A PacerGroup owns the budget and the timer; its member pacers only keep
// their queues. Each round the group grows its budget (the same leaky bucket
// as above) and lets the members send ONE packet each in turn (round robin)
// until the budget is spent, so no viewer waits behind another viewer's
// whole keyframe. The streamer sets the group's rate for the number of
// viewers (LocalStreamer::update_pacing_rate).
//
// Step 39 — BACKING OFF. On the P4 "sendto: No buffer space available"
// (ENOBUFS) means esp-hosted's queue to the Wi-Fi chip is full: the LINK is
// busy for a moment, the packet itself is fine. Dropping it only makes the
// viewer ask for it again, when the link is already full. So the send
// function can answer BUSY: the packet stays at the head of its queue, the
// round ends (the link is shared: no other packet would fit either), and the
// next round tries it again. The queue (in PSRAM on the P4) absorbs the
// moment — but only a MOMENT: `max_busy_wait_ms` (250 ms) bounds it. On a
// busy link every packet that has waited longer is dropped at once
// (counted). The first version used max_queue_ms (2 s) here: two 1080p
// viewers asked more than the P4 -> C5 link carries, the queue filled to
// ~1.7 MB and the picture ran ~2 s behind live. Waiting hides a hiccup; a
// link that is too slow needs a lower bitrate, not a longer queue.
// Step 39b: and whatever the reason (a busy link, or our own loop not
// keeping up), no packet older than `max_delay_ms` (500 ms) is sent: it is
// dropped at the head (counted; the bitrate controller then cuts).
//
//   link full:   pacer ──X  (ENOBUFS)     before: packet lost, NACK, resend
//                pacer  ·   (wait 5 ms)   now:    same packet, next round

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"

namespace wr::rtp {

class PacerGroup;

class Pacer {
 public:
  struct Config {
    uint32_t rate_bps = 10'000'000;  // 2.5 x a 4 Mbit/s video
    int64_t interval_ms = 5;         // how often packets are let out
    int64_t max_queue_ms = 2000;     // never hold a packet longer: speed up instead
    int64_t max_busy_wait_ms = 250;  // Step 39: on a busy link, drop what has waited longer
    int64_t max_delay_ms = 500;      // Step 39b: never send a packet older than this (drop it)
    size_t max_queue_bytes = 4 * 1024 * 1024;  // beyond this, new packets are dropped (counted)
    bool enabled = true;             // false: send at once (to compare)
  };
  // What the send function says about one packet. A plain bool converts:
  // true = it left; false = it failed and is gone (like a network loss).
  // Step 39: busy() = the link is full right now: keep it, try again later.
  struct Outcome {
    enum Kind : uint8_t { Failed, Sent, Busy } kind;
    Outcome(bool ok) : kind(ok ? Sent : Failed) {}
    static Outcome busy() {
      Outcome o(false);
      o.kind = Busy;
      return o;
    }
  };
  // `resend`: the packet was queued with resend = true (Step 34).
  using SendFn = std::function<Outcome(const uint8_t* packet, size_t len, bool resend)>;

  // A pacer of its own: its own budget and timer.
  Pacer(EventLoop& loop, const Config& config, SendFn send);
  // Step 39: a member of `group`: the group's config, budget and timer.
  // The group must outlive the pacer (or be destroyed first: it lets go).
  Pacer(PacerGroup& group, SendFn send);
  ~Pacer();
  Pacer(const Pacer&) = delete;
  Pacer& operator=(const Pacer&) = delete;

  void enqueue(const uint8_t* packet, size_t len, bool resend = false);
  void set_rate(uint32_t bps) { cfg_.rate_bps = bps; }
  uint32_t rate() const;  // in a group: the group's (shared) rate
  // How long until what is queued NOW has left: in a group, every member's
  // queue counts, since they share the rate.
  int64_t drain_ms() const;

  size_t queued_packets() const { return queue_.size(); }
  size_t queued_bytes() const { return queued_bytes_; }
  int64_t oldest_wait_ms() const;  // how long the head of the queue has waited

  uint64_t sent() const { return sent_; }
  uint64_t send_failures() const { return send_failures_; }
  uint64_t dropped() const { return dropped_; }   // queue full, or waited too long on a busy link
  uint64_t busy() const { return busy_; }         // Step 39: tries the link refused (packet kept)
  int64_t max_wait_ms() const { return max_wait_ms_; }  // longest any packet waited
  // The most packets sent within one interval (5 ms) window: the burst the network saw.
  size_t max_burst() const { return max_burst_; }

 private:
  friend class PacerGroup;
  struct Item {
    Bytes data;
    int64_t queued_ms;
    bool resend;
  };
  void process();
  void arm();
  void count_sent(int64_t now);
  // The head of the queue leaves: its size. 0 = the link is busy (the head
  // stays, or is dropped if it has waited too long): end the round.
  size_t send_front(int64_t now);
  // Step 39b: how many ms of budget one round may hold (see pacer.cpp).
  static double budget_cap_ms(const Config& cfg, bool backlogged, int64_t elapsed);
  void count_drop();  // dropped_++, and the group's too (Step 39b reads it)
  void count_busy();  // busy_++, and the group's too

  EventLoop& loop_;
  PacerGroup* group_ = nullptr;  // Step 39: set = the group decides when we send
  Config cfg_;
  SendFn send_;
  std::deque<Item> queue_;
  size_t queued_bytes_ = 0;
  size_t resends_queued_ = 0;  // they are all at the front
  double budget_bytes_ = 0;
  int64_t last_ms_ = 0;
  EventLoop::TimerId timer_ = 0;
  bool armed_ = false;
  bool backlogged_ = false;  // Step 39b: packets were left waiting after the last round
  uint64_t sent_ = 0, send_failures_ = 0, dropped_ = 0, busy_ = 0;
  int64_t max_wait_ms_ = 0;
  size_t max_burst_ = 0;
  int64_t window_start_ms_ = 0;
  size_t window_count_ = 0;
};

// Step 39: one budget and one timer for several pacers (see the top).
class PacerGroup {
 public:
  PacerGroup(EventLoop& loop, const Pacer::Config& config);
  ~PacerGroup();
  PacerGroup(const PacerGroup&) = delete;
  PacerGroup& operator=(const PacerGroup&) = delete;

  void set_rate(uint32_t bps) { cfg_.rate_bps = bps; }
  uint32_t rate() const { return cfg_.rate_bps; }
  const Pacer::Config& config() const { return cfg_; }
  size_t members() const { return members_.size(); }
  size_t queued_bytes() const;  // all members together
  // The most packets the whole group sent within one interval: the burst the link saw.
  size_t max_burst() const { return max_burst_; }
  // Step 39b, for the bitrate controller: how long the oldest packet in any
  // member's queue has waited, and every packet any member ever dropped.
  int64_t oldest_wait_ms() const;
  uint64_t dropped() const { return dropped_; }
  uint64_t busy() const { return busy_; }  // rounds in which the link refused a member's packet

 private:
  friend class Pacer;
  void join(Pacer* p) { members_.push_back(p); }
  void leave(Pacer* p);
  void kick();  // a member queued a packet
  void process();
  void arm();
  bool any_queued() const;

  EventLoop& loop_;
  Pacer::Config cfg_;
  std::vector<Pacer*> members_;
  size_t next_ = 0;  // whose turn it is (round robin)
  double budget_bytes_ = 0;
  int64_t last_ms_ = 0;
  EventLoop::TimerId timer_ = 0;
  bool armed_ = false;
  bool backlogged_ = false;  // Step 39b: packets were left waiting after the last round
  size_t max_burst_ = 0;
  int64_t window_start_ms_ = 0;
  size_t window_count_ = 0;
  uint64_t dropped_ = 0, busy_ = 0;
};

}  // namespace wr::rtp
