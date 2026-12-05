// rtp/video_sender.h — one viewer's video stream: frames in, RTP packets out (Step 30b).
//
// A FrameSink (Step 30a), one per viewer. For every frame on the bus:
//
//   frame ──H264Packetizer──> payloads (as pieces)
//         ──RTP header──────> sequence + 1 per packet, one timestamp per
//                             frame, marker on the last packet, this viewer's SSRC
//         ──SRTP (optional)─> this viewer's key; encrypted while copied out of
//                             the shared frame into this sender's packet buffer
//         ──callback────────> the packet (Step 31: to the pacer and the socket)
//
// The TIMESTAMP comes from the frame's capture time on the 90 kHz video clock
// (RFC 6184 §5.1), from a random starting value:
//     timestamp = start + (capture_us − first capture_us) × 90 000 / 1 000 000
// so the receiver sees exactly how far apart the pictures were taken, even if
// they were sent unevenly. (Step 31 looks at this closely, with pacing.)
//
// Each viewer has its own sequence numbers, timestamps, SSRC and SRTP keys —
// a viewer who joins later starts its own count; the frames are the same.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include "core/bytes.h"
#include "media/frame_bus.h"
#include "rtp/h264_packetizer.h"
#include "srtp/srtp.h"

namespace wr::rtp {

class VideoSender : public media::FrameSink {
 public:
  enum class Encryption {
    None,     // plain RTP (tests, .pcap files Wireshark can read)
    TwoPass,  // copy the payload into the packet, then srtp::Sender::protect_rtp() in place
    OnePass,  // protect_rtp_gather(): encrypt while copying (the default with SRTP)
  };
  struct Config {
    uint8_t payload_type = 96;  // what the SDP said for H264/90000
    uint32_t ssrc = 0;          // 0: pick a random one
    size_t max_payload = h264::kDefaultRtpPayload;
    srtp::Sender* srtp = nullptr;  // this viewer's outgoing keys; needed unless Encryption::None
    Encryption encryption = Encryption::None;
    // Normally random (RFC 3550 §5.1). Fixed values make packets repeatable:
    // tests compare two senders byte for byte.
    int32_t first_sequence = -1;   // -1: random below 32768
    int64_t first_timestamp = -1;  // -1: random
  };
  // Called for every packet, in order. `last`: the last packet of the frame.
  // The bytes are valid only during the call.
  using PacketFn = std::function<void(const uint8_t* packet, size_t len, const media::Frame& frame, bool last)>;

  VideoSender(const Config& config, PacketFn on_packet);

  void on_frame(const media::FramePtr& frame) override;

  uint32_t ssrc() const { return ssrc_; }
  uint16_t next_sequence() const { return seq_; }
  uint32_t timestamp_for(int64_t capture_us) const;  // valid after the first frame
  uint64_t packets() const { return packets_; }
  uint64_t bytes() const { return bytes_; }  // RTP (or SRTP) bytes, headers included
  uint64_t frames() const { return frames_; }
  uint64_t errors() const { return errors_; }  // packets SRTP refused (not sent)

 private:
  Config cfg_;
  PacketFn on_packet_;
  H264Packetizer packetizer_;
  RtpPayload payload_;
  Bytes buf_;  // one packet: header + payload + SRTP tag
  uint32_t ssrc_;
  uint16_t seq_;
  uint32_t ts_start_;
  bool started_ = false;
  int64_t first_capture_us_ = 0;
  uint64_t packets_ = 0, bytes_ = 0, frames_ = 0, errors_ = 0;
};

}  // namespace wr::rtp
