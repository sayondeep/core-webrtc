// rtp/packet_history.h — the packets we sent, kept a moment for resending (Step 34).
//
// NACK (RFC 4585 §6.2.1, RTPFB FMT 1): the receiver names the sequence numbers
// it is missing. We look them up here and send them AGAIN. A lost packet then
// costs about one round trip of delay instead of a broken picture until the
// next keyframe (Step 33: ~3 s with Chrome).
//
//   we:      ... 101 102 [103 lost] 104 105
//   viewer:  "103 is missing" ──NACK──► we: 103 again, from here
//   viewer:  103 arrives, the frame completes, nothing frozen
//
// WHAT IS KEPT: each packet AS IT LEFT, already SRTP-encrypted. A resend is
// the same bytes again, no crypto (on the P4 that is ~0.5 ms saved per
// packet), and the same SRTP index: the receiver never saw it, so its replay
// check accepts it (and drops it, correctly, if the original turns up too).
//
// HOW LONG: a packet older than the receiver's jitter buffer (Chrome's is
// some hundreds of ms) is useless; bounded by AGE and by BYTES, whichever
// comes first. 1 s at 5 Mbit/s is ~625 kB.
//
// WHEN NOT TO RESEND (the rules libwebrtc uses too):
//   - not here: too old, or not sent yet (still in the pacer)  -> NotFound;
//     the receiver will give up and ask for a keyframe (PLI, Step 33)
//   - already resent less than one RTT ago: this NACK was sent before our
//     resend could have arrived                                 -> TooSoon
//   - over the resend budget (a share of the pacing rate): loss often MEANS
//     congestion, and resending everything would deepen it      -> RateLimited
//
// PLAIN RETRANSMISSION (RFC 4585 allows it): the same SSRC and sequence
// number. The alternative, RTX (RFC 4588), wraps the packet in a stream of
// its own (own payload type, SSRC, sequence numbers; the original number in
// the first 2 payload bytes) so the receiver can tell a resend from a late
// original — what bandwidth estimation (B1) needs. Not done yet.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>

#include "core/bytes.h"

namespace wr::rtp {

class PacketHistory {
 public:
  struct Config {
    int64_t max_age_ms = 1000;
    size_t max_bytes = 1024 * 1024;
    uint32_t max_resend_bps = 0;  // 0: no budget (resend everything asked)
  };
  enum class Verdict { Resend, NotFound, TooSoon, RateLimited };

  explicit PacketHistory(const Config& config) : cfg_(config) {}

  // Every packet as it leaves (in sequence order), with its sequence number.
  void store(uint16_t seq, const uint8_t* packet, size_t len, int64_t now_ms);
  // A NACKed sequence number. On Resend, *packet points to the stored bytes
  // (valid until the next store). rtt_ms < 0: not known.
  Verdict request(uint16_t seq, int64_t rtt_ms, int64_t now_ms, const Bytes** packet);

  void set_max_resend_bps(uint32_t bps) { cfg_.max_resend_bps = bps; }
  size_t packets() const { return entries_.size(); }
  size_t bytes() const { return bytes_; }

  struct Counters {
    uint64_t requested = 0, resent = 0, not_found = 0, too_soon = 0, rate_limited = 0;
    uint64_t resent_bytes = 0;
    size_t peak_bytes = 0, peak_packets = 0;
  };
  const Counters& counters() const { return counters_; }
  static const char* verdict_name(Verdict v);

 private:
  struct Entry {
    uint16_t seq;
    Bytes data;
    int64_t sent_ms;        // the original
    int64_t resent_ms = 0;  // the last resend
    int resends = 0;
  };
  void evict(int64_t now_ms);
  static constexpr uint16_t kMaxGap = 64;  // missing numbers filled with empty entries; more = a new sequence

  Config cfg_;
  std::deque<Entry> entries_;  // consecutive sequence numbers, oldest first
  size_t bytes_ = 0;
  Counters counters_;
  double budget_bytes_ = 0;  // resend budget, a token bucket
  int64_t budget_ms_ = -1;
};

}  // namespace wr::rtp
