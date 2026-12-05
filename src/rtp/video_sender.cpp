// rtp/video_sender.cpp — see video_sender.h. Step 30b.

#include "rtp/video_sender.h"

#include <cstring>

#include "platform/platform.h"
#include "rtp/rtp.h"

namespace wr::rtp {

namespace {
uint32_t random32() {
  uint8_t b[4];
  platform::fill_random(b, sizeof b);
  return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
}
}  // namespace

VideoSender::VideoSender(const Config& config, PacketFn on_packet)
    : cfg_(config),
      on_packet_(std::move(on_packet)),
      packetizer_(config.max_payload),
      buf_(kHeaderLen + config.max_payload + srtp::kRtpOverhead) {
  ssrc_ = cfg_.ssrc ? cfg_.ssrc : random32();
  // A random start, below 32768: the receiver's first index estimate can
  // then never mistake it for a wrapped one (Step 22, srtp_why_senders_start_below_32768).
  seq_ = cfg_.first_sequence >= 0 ? uint16_t(cfg_.first_sequence) : uint16_t(random32() & 0x7fff);
  ts_start_ = cfg_.first_timestamp >= 0 ? uint32_t(cfg_.first_timestamp) : random32();
  if (cfg_.encryption != Encryption::None && !cfg_.srtp) cfg_.encryption = Encryption::None;
}

uint32_t VideoSender::timestamp_for(int64_t capture_us) const {
  // 90 000 ticks per second. int64 first, then wrap to 32 bits as RTP does.
  int64_t ticks = (capture_us - first_capture_us_) * 90000 / 1000000;
  return uint32_t(ts_start_ + uint32_t(ticks));
}

void VideoSender::on_frame(const media::FramePtr& frame) {
  if (!frame || frame->codec != media::Codec::H264) return;
  if (!started_) {
    first_capture_us_ = frame->capture_us;
    started_ = true;
  }
  Header h;
  h.payload_type = cfg_.payload_type;
  h.timestamp = timestamp_for(frame->capture_us);  // the same for every packet of the frame
  h.ssrc = ssrc_;

  packetizer_.begin(*frame);
  while (packetizer_.next(payload_)) {
    h.sequence = seq_;
    h.marker = payload_.last;
    uint8_t header[kHeaderLen];
    write_header(h, header);

    size_t len = 0;
    srtp::Status st = srtp::Status::Ok;
    switch (cfg_.encryption) {
      case Encryption::None:
      case Encryption::TwoPass: {
        // Copy the header and every piece into the packet buffer...
        std::memcpy(buf_.data(), header, kHeaderLen);
        len = kHeaderLen;
        for (const Piece& p : payload_.pieces) {
          std::memcpy(buf_.data() + len, p.data, p.size);
          len += p.size;
        }
        // ...then, with SRTP, a second pass over the payload in place.
        if (cfg_.encryption == Encryption::TwoPass) st = cfg_.srtp->protect_rtp(buf_.data(), len, buf_.size());
        break;
      }
      case Encryption::OnePass:
        st = cfg_.srtp->protect_rtp_gather(header, kHeaderLen, payload_.pieces.data(), payload_.pieces.size(),
                                           buf_.data(), buf_.size(), len);
        break;
    }
    seq_++;  // used even if SRTP refused it: never reuse a sequence number (and SRTP index)
    if (st != srtp::Status::Ok) {
      errors_++;
      continue;
    }
    packets_++;
    bytes_ += len;
    on_packet_(buf_.data(), len, *frame, payload_.last);
  }
  frames_++;
}

}  // namespace wr::rtp
