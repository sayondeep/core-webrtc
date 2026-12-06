// rtp/receive_stats.h — what a RECEIVER counts to fill a report block (Step 32).
//
// The other end of rtcp_reporter.h: what Chrome does for our video, done by
// us. Used now by the tests (a viewer that reports, so the camera has
// something to compute RTT and loss from), later for the streams WE receive:
// talk-back audio (Step 43), received video (B2).
//
// The rules are RFC 3550's appendix, in three parts:
//
// A.1 SEQUENCE NUMBERS. 16 bits wrap every 65536 packets (at 400 packets/s,
//     every 2.7 minutes), so we extend them: cycles × 65536 + seq. A packet
//     "newer" by less than half the space moves the highest forward (and adds
//     a cycle if it wrapped); an older one is late, counted, nothing else.
//
// A.3 LOSS.   expected = highest − first + 1;   lost = expected − received.
//     Late duplicates count as received, so `lost` can go below zero: that
//     is why cumulative lost is SIGNED. The fraction is over the last
//     interval only (since the previous report), × 256.
//
// A.8 JITTER. How unevenly packets arrive, compared with when they were sent:
//       transit = arrival time (in RTP clock units) − RTP timestamp
//       D       = this transit − previous transit
//       J      += (|D| − J) / 16          (a running average, gain 1/16)
//     A perfectly even network gives J = 0, whatever its delay.
//     All packets of one video frame share a timestamp but are sent spread
//     out by the pacer (Step 31); counting every one would report the pacing
//     as jitter. Like libwebrtc, we update only on a NEW timestamp (the first
//     packet of each frame).
//
// LSR / DLSR: from the sender's last SR, the middle 32 bits of its NTP time
// and how long ago it arrived — the echo that lets the SENDER compute RTT.
//
// One source (SSRC) per object; the first packet chooses it.

#pragma once

#include <cstddef>
#include <cstdint>

#include "rtp/rtcp.h"

namespace wr::rtp {

class ReceiveStatistics {
 public:
  explicit ReceiveStatistics(uint32_t clock_rate = 90000) : clock_rate_(clock_rate) {}

  // Every RTP packet received (decrypted), with its arrival time on the steady clock.
  void on_rtp(const uint8_t* packet, size_t len, int64_t arrival_us);
  // The sender's SR arrived (its NTP time), for LSR/DLSR.
  void on_sender_report(uint32_t ssrc, uint64_t ntp, int64_t arrival_us);

  // The block for our next RR. False before the first packet. Starts a new
  // interval for fraction_lost.
  bool report_block(int64_t now_us, rtcp::ReportBlock& out);

  uint32_t ssrc() const { return ssrc_; }
  uint64_t received() const { return received_; }
  uint32_t extended_highest() const { return cycles_ + max_seq_; }
  int64_t expected() const { return have_ ? int64_t(extended_highest()) - int64_t(base_seq_) + 1 : 0; }
  int64_t lost() const { return expected() - int64_t(received_); }
  uint32_t jitter() const { return jitter_q4_ >> 4; }  // RTP clock units
  double jitter_ms() const { return jitter() * 1000.0 / clock_rate_; }

 private:
  uint32_t clock_rate_;
  bool have_ = false;
  uint32_t ssrc_ = 0;
  uint16_t max_seq_ = 0;
  uint32_t cycles_ = 0;     // wraps × 65536
  uint32_t base_seq_ = 0;   // the first sequence number (extended)
  uint64_t received_ = 0;
  int64_t expected_prior_ = 0;
  uint64_t received_prior_ = 0;
  // Jitter, ×16 (RFC 3550 A.8 keeps 4 fraction bits so the /16 keeps its precision).
  uint32_t jitter_q4_ = 0;
  uint32_t last_transit_ = 0;
  uint32_t last_timestamp_ = 0;
  bool have_transit_ = false;
  uint32_t lsr_ = 0;           // compact NTP of the last SR
  int64_t lsr_arrival_us_ = 0;
};

}  // namespace wr::rtp
