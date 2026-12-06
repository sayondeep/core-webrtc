// rtp/nack_tracker.h — a RECEIVER's side of NACK: which packets to ask for, and when (Step 34).
//
// The other end of packet_history.h. Used now by the tests' viewer (the
// camera needs someone who asks); later by the streams we receive (B2).
//
//   - A sequence number jumps ahead: every number skipped is MISSING.
//   - A missing one arrives (late, or resent): no longer missing.
//   - due(): the missing numbers to ask for now. Each is asked again only
//     after an RTT (the resend could not have arrived sooner), at most
//     `max_tries` times, and forgotten after `max_age_ms` (a frame that late
//     is useless: ask for a keyframe instead, Step 33).
//
// Chrome does the same (libwebrtc's NackRequester), with one difference
// worth knowing: it waits a little before the FIRST NACK in case the packet
// was only reordered, not lost. On a single path (no reordering) we ask at once.

#pragma once

#include <cstdint>
#include <map>
#include <vector>

namespace wr::rtp {

class NackTracker {
 public:
  struct Config {
    int max_tries = 10;
    int64_t max_age_ms = 1000;
    size_t max_missing = 1000;  // a huge jump (a restart, an attack) is not 30 000 NACKs
  };
  explicit NackTracker(const Config& config) : cfg_(config) {}
  NackTracker() : NackTracker(Config{}) {}

  void on_packet(uint16_t seq, int64_t now_ms);
  std::vector<uint16_t> due(int64_t now_ms, int64_t rtt_ms);

  size_t missing() const { return missing_.size(); }
  uint64_t recovered() const { return recovered_; }  // missing ones that arrived after all
  uint64_t gave_up() const { return gave_up_; }

 private:
  struct Missing {
    int64_t since_ms;
    int64_t asked_ms = -1;
    int tries = 0;
  };
  Config cfg_;
  bool have_ = false;
  uint16_t highest_ = 0;
  std::map<uint16_t, Missing> missing_;  // (small: a handful at a time)
  uint64_t recovered_ = 0, gave_up_ = 0;
};

}  // namespace wr::rtp
