// rtp/h264_depacketizer.cpp — see h264_depacketizer.h. Step 30b.

#include "rtp/h264_depacketizer.h"

#include <utility>

#include "rtp/rtp.h"

namespace wr::rtp {

bool H264Depacketizer::bad(const char* why) {
  bad_packets_++;
  last_error_ = why;
  cur_.complete = false;
  return false;
}

void H264Depacketizer::start_frame(uint32_t ts, bool gap) {
  cur_ = DepacketizedFrame();
  cur_.timestamp = ts;
  cur_.gap_before = gap;
  in_frame_ = true;
  fu_active_ = false;
  fu_.clear();
}

void H264Depacketizer::append_nal(const uint8_t* nal, size_t size) {
  static const uint8_t kStartCode[4] = {0, 0, 0, 1};
  cur_.annex_b.insert(cur_.annex_b.end(), kStartCode, kStartCode + 4);
  cur_.annex_b.insert(cur_.annex_b.end(), nal, nal + size);
  cur_.nal_units++;
  if ((nal[0] & 0x1f) == 5) cur_.keyframe = true;
}

bool H264Depacketizer::push(const uint8_t* packet, size_t len, DepacketizedFrame& out) {
  Header h;
  size_t off, plen;
  if (!parse_header(packet, len, h, off, plen)) return bad("not an RTP packet");

  // Sequence: a jump means packets were lost (or reordered: not handled here).
  bool gap = have_seq_ && h.sequence != uint16_t(last_seq_ + 1);
  have_seq_ = true;
  last_seq_ = h.sequence;

  if (in_frame_ && h.timestamp != cur_.timestamp) {
    // A new frame began before the old one saw its marker: its last packet
    // was lost. Throw the unfinished frame away.
    frames_dropped_++;
    in_frame_ = false;
  }
  if (!in_frame_) {
    start_frame(h.timestamp, gap);
  } else if (gap) {
    cur_.complete = false;
    if (fu_active_) {  // the missing packet may have been a piece of this unit
      fu_active_ = false;
      fu_.clear();
    }
  }
  cur_.packets++;

  const uint8_t* p = packet + off;
  if (plen == 0) return bad("empty payload");
  if (cur_.annex_b.size() + fu_.size() + plen > kMaxFrameBytes) {
    in_frame_ = false;  // give up on this frame altogether
    fu_active_ = false;
    fu_.clear();
    frames_dropped_++;
    return bad("frame larger than kMaxFrameBytes");
  }
  const uint8_t type = p[0] & 0x1f;

  if (type >= 1 && type <= 23) {
    append_nal(p, plen);  // single NAL unit packet
  } else if (type == 24) {
    // STAP-A: 16-bit size, unit, 16-bit size, unit ...
    size_t i = 1;
    while (i < plen) {
      if (i + 2 > plen) return bad("STAP-A cut off in a size");
      size_t n = size_t(p[i] << 8 | p[i + 1]);
      i += 2;
      if (n == 0 || i + n > plen) return bad("STAP-A unit runs past the packet");
      append_nal(p + i, n);
      i += n;
    }
  } else if (type == 28) {
    if (plen < 2) return bad("FU-A without its header");
    const bool start = p[1] & 0x80, end = p[1] & 0x40;
    if (start) {
      // Rebuild the NAL header: F and NRI from the indicator, type from the FU header.
      fu_.assign(1, uint8_t((p[0] & 0xe0) | (p[1] & 0x1f)));
      fu_active_ = true;
    } else if (!fu_active_) {
      // A middle or end piece without its start: the start was lost.
      cur_.complete = false;
    }
    if (fu_active_) {
      fu_.insert(fu_.end(), p + 2, p + plen);
      if (end) {
        append_nal(fu_.data(), fu_.size());
        fu_active_ = false;
        fu_.clear();
      }
    }
  } else {
    return bad("payload type not in packetization-mode 1 (STAP-B, MTAP, FU-B)");
  }

  if (!h.marker) return false;
  if (fu_active_) cur_.complete = false;  // a unit's last piece never came
  in_frame_ = false;
  frames_++;
  out = std::move(cur_);
  return true;
}

}  // namespace wr::rtp
