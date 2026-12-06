// rtp/rtcp_reporter.h — a SENDER's RTCP: our reports out, the viewer's reports in (Step 32).
//
// One per stream we send (per viewer, like VideoSender):
//
//   OUT, about once a second, one compound packet:
//       SR    "at NTP time T our RTP clock read X; N packets, B payload bytes so far"
//       SDES  CNAME, the name in our SDP's a=ssrc:<ssrc> cname:<name>
//   and BYE (after a last SR) when the stream stops.
//
//   IN, every compound packet from the viewer (PeerConnection::on_rtcp):
//       report blocks about our SSRC  -> loss, jitter, highest sequence, RTT
//       PLI, FIR about our SSRC       -> on_keyframe_request (Step 33)
//       NACK about our SSRC           -> on_nack (Step 34)
//       TWCC, REMB                    -> counted (bandwidth estimation, B1)
//       BYE                           -> counted
//
// WHEN TO SEND (RFC 3550 §6.2-6.3). The RFC sizes the interval so RTCP uses
// 5 % of the session's bandwidth, never less than 5 s — written for multicast
// sessions with thousands of members. WebRTC has two members per session and
// RFC 8834 §5.1.3 lets it report more often; libwebrtc sends every 1 s for
// video (5 s for audio). We do the same, each interval RANDOMISED between
// 0.5× and 1.5× (§6.3.1): senders that started together must not report in
// lockstep forever. The first report goes after half an interval.
//
// SR OR RR: a source that has sent no RTP yet is not a "sender" and has no
// sender info to give: it sends an empty RR (Chrome as a viewer does exactly
// that, from SSRC 1: Step 21's packets).
//
// THE SR's TWO CLOCKS must describe the SAME instant: NTP time from our steady
// clock (rtcp::ntp_from_steady_us), RTP time from the same clock through the
// stream's own mapping (VideoSender::timestamp_for: capture time -> 90 kHz).
// The receiver uses the pair to place every packet's RTP timestamp in real
// time — audio and video, each with its own SR, line up (lip sync, Step 44).
//
// The packet and byte counts are of packets that really LEFT (after the
// pacer): the receiver compares them with what it got.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/loop.h"
#include "rtp/rtcp.h"

namespace wr::rtp {

class RtcpReporter {
 public:
  struct Config {
    uint32_t ssrc = 0;
    std::string cname;
    uint32_t clock_rate = 90000;
    int64_t interval_ms = 1000;
  };
  using SendFn = std::function<bool(const uint8_t* packet, size_t len)>;  // plain RTCP: SRTCP is the caller's job
  using RtpClockFn = std::function<uint32_t(int64_t steady_us)>;          // our RTP clock at that instant

  // What the viewer last told us about our stream.
  struct Remote {
    bool valid = false;
    uint32_t reporter_ssrc = 0;
    double fraction_lost = 0;     // 0..1, over the viewer's last interval
    int32_t cumulative_lost = 0;  // since the start
    uint32_t highest_seq = 0;     // extended
    double jitter_ms = 0;
    int64_t rtt_us = -1;          // -1: not known yet (no SR of ours echoed)
    int64_t received_us = 0;      // when the report came (steady clock)
  };
  struct Counters {
    uint64_t sent = 0;            // compound packets we sent
    uint64_t sender_reports = 0;  // of which with an SR
    uint64_t send_failures = 0;
    uint64_t received = 0;        // compound packets from the viewer
    uint64_t malformed = 0;
    uint64_t report_blocks = 0;   // about OUR ssrc
    uint64_t pli = 0, fir = 0, nack_messages = 0, nacked_packets = 0, twcc = 0, remb = 0, byes = 0, other = 0;
    uint64_t fir_repeats = 0;          // Step 33: a FIR number seen before (not a new request)
    uint64_t not_about_us = 0;         // PLI/FIR about another SSRC
  };

  RtcpReporter(EventLoop& loop, Config config, SendFn send, RtpClockFn rtp_clock);
  ~RtcpReporter();
  RtcpReporter(const RtcpReporter&) = delete;
  RtcpReporter& operator=(const RtcpReporter&) = delete;

  void start();  // schedules the first report
  // Every RTP packet that left (plain RTP, before SRTP): for the counts in our SR.
  void on_rtp_sent(const uint8_t* packet, size_t len);
  // A compound packet from the viewer, decrypted.
  void on_rtcp(const uint8_t* packet, size_t len);
  // Last words: SR + SDES + BYE, and no more reports. False if it could not be sent.
  bool send_bye();

  const Remote& remote() const { return remote_; }
  int64_t min_rtt_us() const { return min_rtt_us_; }  // -1 until the first
  const Counters& counters() const { return counters_; }
  uint32_t packets_sent() const { return packets_; }
  uint32_t octets_sent() const { return octets_; }

  std::function<void(const std::string&)> on_log;  // the first SR, the first report about us
  // Step 33: the viewer wants a keyframe ("PLI" or "FIR"). Repeated FIRs are filtered out here.
  std::function<void(const char* what)> on_keyframe_request;
  // Step 34: the sequence numbers the viewer is missing (one NACK message).
  std::function<void(const std::vector<uint16_t>& seqs)> on_nack;

 private:
  void schedule(int64_t base_ms);
  bool send_report(bool bye);
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  EventLoop& loop_;
  Config cfg_;
  SendFn send_;
  RtpClockFn rtp_clock_;
  EventLoop::TimerId timer_ = 0;
  bool armed_ = false;
  bool stopped_ = false;
  uint32_t packets_ = 0, octets_ = 0;
  Remote remote_;
  int64_t min_rtt_us_ = -1;
  bool have_fir_seq_ = false;  // the last FIR number per viewer (one viewer per reporter)
  uint32_t fir_sender_ = 0;
  uint8_t fir_seq_ = 0;
  Counters counters_;
  Bytes buf_;
};

}  // namespace wr::rtp
