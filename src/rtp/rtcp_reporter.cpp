// rtp/rtcp_reporter.cpp — see rtcp_reporter.h. Step 32.

#include "rtp/rtcp_reporter.h"

#include <cstdio>

#include "platform/platform.h"
#include "rtp/rtp.h"

namespace wr::rtp {

RtcpReporter::RtcpReporter(EventLoop& loop, Config config, SendFn send, RtpClockFn rtp_clock)
    : loop_(loop), cfg_(std::move(config)), send_(std::move(send)), rtp_clock_(std::move(rtp_clock)) {
  if (cfg_.interval_ms < 10) cfg_.interval_ms = 10;
}

RtcpReporter::~RtcpReporter() {
  if (armed_) loop_.cancel_timer(timer_);
}

void RtcpReporter::start() {
  stopped_ = false;
  schedule(cfg_.interval_ms / 2);  // the first one soon: the viewer can sync and measure RTT early
}

void RtcpReporter::schedule(int64_t base_ms) {
  if (armed_ || stopped_) return;
  // × a random factor in [0.5, 1.5) (RFC 3550 §6.3.1).
  uint8_t r[2];
  platform::fill_random(r, sizeof r);
  double factor = 0.5 + (r[0] << 8 | r[1]) / 65536.0;
  int64_t wait = int64_t(base_ms * factor);
  if (wait < 1) wait = 1;
  armed_ = true;
  timer_ = loop_.add_timer(wait, [this] {
    armed_ = false;
    send_report(false);
    schedule(cfg_.interval_ms);
  });
}

void RtcpReporter::on_rtp_sent(const uint8_t* packet, size_t len) {
  Header h;
  size_t off, plen;
  if (!parse_header(packet, len, h, off, plen)) return;
  packets_++;
  octets_ += uint32_t(plen);  // payload only (RFC 3550 §6.4.1: "not including header or padding")
}

bool RtcpReporter::send_report(bool bye) {
  buf_.clear();
  const bool sender = packets_ > 0;
  if (sender) {
    // Both clocks read at the same instant.
    const int64_t now = platform::now_us();
    rtcp::SenderInfo si;
    si.ntp = rtcp::ntp_from_steady_us(now);
    si.rtp_timestamp = rtp_clock_ ? rtp_clock_(now) : 0;
    si.packets = packets_;
    si.octets = octets_;
    rtcp::write_sr(buf_, cfg_.ssrc, si);  // no report blocks: we receive nothing (yet: Step 39)
    if (counters_.sender_reports == 0) {
      char line[200];
      std::snprintf(line, sizeof line,
                    "rtcp: first SR sent: NTP %u.%06u s, RTP %u, %u packets, %u payload bytes (+ SDES cname %s)",
                    unsigned(si.ntp >> 32), unsigned((si.ntp & 0xffffffffULL) * 1000000 >> 32), unsigned(si.rtp_timestamp),
                    unsigned(si.packets), unsigned(si.octets), cfg_.cname.c_str());
      log(line);
    }
  } else {
    rtcp::write_rr(buf_, cfg_.ssrc);  // nothing sent yet: not a sender, an empty RR
  }
  rtcp::write_sdes_cname(buf_, cfg_.ssrc, cfg_.cname);
  if (bye) rtcp::write_bye(buf_, cfg_.ssrc);
  bool ok = send_ && send_(buf_.data(), buf_.size());
  if (!ok) return counters_.send_failures++, false;
  counters_.sent++;
  if (sender) counters_.sender_reports++;
  return true;
}

bool RtcpReporter::send_bye() {
  if (stopped_) return false;
  stopped_ = true;
  if (armed_) loop_.cancel_timer(timer_), armed_ = false;
  return send_report(true);
}

void RtcpReporter::on_rtcp(const uint8_t* packet, size_t len) {
  const int64_t now = platform::now_us();
  rtcp::Compound c;
  std::string why;
  if (!rtcp::parse(packet, len, c, &why)) {
    if (counters_.malformed++ == 0) log("rtcp: dropped a malformed packet from the viewer: " + why + " (only the first is logged)");
    return;
  }
  counters_.received++;
  for (const rtcp::Report& r : c.reports)
    for (const rtcp::ReportBlock& b : r.blocks) {
      if (b.ssrc != cfg_.ssrc) continue;  // about another stream (another m-line)
      counters_.report_blocks++;
      remote_.valid = true;
      remote_.reporter_ssrc = r.ssrc;
      remote_.fraction_lost = b.fraction_lost / 256.0;
      remote_.cumulative_lost = b.cumulative_lost;
      remote_.highest_seq = b.highest_seq;
      remote_.jitter_ms = b.jitter * 1000.0 / cfg_.clock_rate;
      remote_.received_us = now;
      int64_t rtt = rtcp::rtt_us(rtcp::ntp_compact(rtcp::ntp_from_steady_us(now)), b.lsr, b.dlsr);
      if (rtt >= 0) {
        remote_.rtt_us = rtt;
        if (min_rtt_us_ < 0 || rtt < min_rtt_us_) min_rtt_us_ = rtt;
      }
      if (counters_.report_blocks == 1 || (rtt >= 0 && min_rtt_us_ == rtt && counters_.report_blocks <= 3)) {
        char line[240];
        std::snprintf(line, sizeof line,
                      "rtcp: report about our stream from 0x%08x: lost %u/256 (total %d), highest seq %u, "
                      "jitter %u (%.2f ms), LSR %08x DLSR %.1f ms -> RTT %s",
                      unsigned(r.ssrc), unsigned(b.fraction_lost), int(b.cumulative_lost), unsigned(b.highest_seq),
                      unsigned(b.jitter), remote_.jitter_ms, unsigned(b.lsr), rtcp::compact_to_us(b.dlsr) / 1000.0,
                      rtt >= 0 ? (std::to_string(rtt / 1000.0).substr(0, 6) + " ms").c_str()
                               : "unknown (no SR of ours echoed yet)");
        log(line);
      }
    }
  for (const rtcp::Feedback& f : c.feedback) {
    if (f.type == rtcp::kPSFB && f.fmt == rtcp::kFmtPli) {
      counters_.pli++;
      if (f.media_ssrc != cfg_.ssrc) counters_.not_about_us++;
      else if (on_keyframe_request) on_keyframe_request("PLI");
    } else if (f.type == rtcp::kPSFB && f.fmt == rtcp::kFmtFir) {
      counters_.fir++;
      for (const auto& e : f.fir) {
        if (e.first != cfg_.ssrc) {
          counters_.not_about_us++;
          continue;
        }
        // RFC 5104 §4.3.1.2: same number = the same request, sent again.
        if (have_fir_seq_ && fir_sender_ == f.sender_ssrc && fir_seq_ == e.second) {
          counters_.fir_repeats++;
          continue;
        }
        have_fir_seq_ = true;
        fir_sender_ = f.sender_ssrc;
        fir_seq_ = e.second;
        if (on_keyframe_request) on_keyframe_request("FIR");
      }
    }
    else if (f.type == rtcp::kPSFB && f.fmt == rtcp::kFmtAfb) counters_.remb++;
    else if (f.type == rtcp::kRTPFB && f.fmt == rtcp::kFmtNack) {
      counters_.nack_messages++;
      counters_.nacked_packets += f.nack.size();
      if (f.media_ssrc != cfg_.ssrc) counters_.not_about_us++;
      else if (on_nack && !f.nack.empty()) on_nack(f.nack);
    }
    else if (f.type == rtcp::kRTPFB && f.fmt == rtcp::kFmtTwcc) counters_.twcc++;
    else counters_.other++;
  }
  counters_.byes += c.byes.size();
  counters_.other += uint64_t(c.other);
}

}  // namespace wr::rtp
