// rtp/receive_stats.cpp — see receive_stats.h. Step 32.

#include "rtp/receive_stats.h"

#include "rtp/rtp.h"

namespace wr::rtp {

void ReceiveStatistics::on_rtp(const uint8_t* packet, size_t len, int64_t arrival_us) {
  Header h;
  size_t off, plen;
  if (!parse_header(packet, len, h, off, plen)) return;
  if (!have_) {
    have_ = true;
    ssrc_ = h.ssrc;
    max_seq_ = h.sequence;
    base_seq_ = h.sequence;
  } else if (h.ssrc != ssrc_) {
    return;  // another source: not ours to count
  } else if (seq_newer(h.sequence, max_seq_)) {
    if (h.sequence < max_seq_) cycles_ += 65536;  // went past 65535 back to 0
    max_seq_ = h.sequence;
  }
  // (Older = late or duplicate: counted as received, nothing else. RFC 3550
  // A.1 also handles a sender restarting its numbers — a jump of thousands —
  // with a "probation" of two packets; our senders never do that.)
  received_++;

  // Jitter (A.8), on the first packet of each new frame.
  if (have_transit_ && h.timestamp == last_timestamp_) return;
  uint32_t arrival = uint32_t(uint64_t(arrival_us) * clock_rate_ / 1000000);  // our clock in RTP units
  uint32_t transit = arrival - h.timestamp;  // its offset is meaningless; only changes matter
  if (have_transit_) {
    int32_t d = int32_t(transit - last_transit_);
    uint32_t ad = uint32_t(d < 0 ? -d : d);
    // J += (|D| − J) / 16, in fixed point with 4 fraction bits:
    jitter_q4_ += ad - ((jitter_q4_ + 8) >> 4);
  }
  have_transit_ = true;
  last_transit_ = transit;
  last_timestamp_ = h.timestamp;
}

void ReceiveStatistics::on_sender_report(uint32_t ssrc, uint64_t ntp, int64_t arrival_us) {
  if (have_ && ssrc != ssrc_) return;
  lsr_ = rtcp::ntp_compact(ntp);
  lsr_arrival_us_ = arrival_us;
}

bool ReceiveStatistics::report_block(int64_t now_us, rtcp::ReportBlock& out) {
  if (!have_) return false;
  out = rtcp::ReportBlock{};
  out.ssrc = ssrc_;
  int64_t lost = this->lost();
  out.cumulative_lost = lost > 0x7fffff ? 0x7fffff : lost < -0x800000 ? -0x800000 : int32_t(lost);  // 24 bits
  // A.3: the fraction over this interval only.
  int64_t expected_interval = expected() - expected_prior_;
  int64_t received_interval = int64_t(received_ - received_prior_);
  int64_t lost_interval = expected_interval - received_interval;
  expected_prior_ = expected();
  received_prior_ = received_;
  if (expected_interval > 0 && lost_interval > 0) {
    int64_t f = (lost_interval << 8) / expected_interval;
    out.fraction_lost = uint8_t(f > 255 ? 255 : f);  // everything lost = 256/256: one byte holds 255
  }
  out.highest_seq = extended_highest();
  out.jitter = jitter();
  if (lsr_ != 0) {
    out.lsr = lsr_;
    out.dlsr = rtcp::us_to_compact(now_us - lsr_arrival_us_);
  }
  return true;
}

}  // namespace wr::rtp
