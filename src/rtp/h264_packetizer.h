// rtp/h264_packetizer.h — one H.264 frame into RTP payloads (RFC 6184), Step 30b.
//
// RFC 6184 packetization-mode 1 ("non-interleaved", what every WebRTC peer
// offers). Every payload starts with a byte laid out like a NAL header,
// F | NRI | type, and the type says how to read the rest:
//
//   1–23  SINGLE NAL UNIT (§5.6): the NAL unit as it is, without start code.
//         | NAL header | NAL payload ... |
//
//   24    STAP-A (§5.7.1): small NAL units of one frame sharing a packet,
//         typically SPS + PPS in front of a keyframe.
//         | 0x78 (F=0, NRI=max of the units, 24) | size | NAL | size | NAL | ...
//         (each size 16 bits, big-endian)
//
//   28    FU-A (§5.8): one large NAL unit in pieces.
//         | FU indicator: F NRI 28 | FU header: S E R type | piece of the NAL payload |
//         The NAL header byte itself is NOT sent: its F and NRI ride in the FU
//         indicator, its type in the FU header, and the receiver rebuilds it.
//         S = first piece, E = last. Lose one piece and the NAL unit is lost.
//
// The same rule as Step 29's count_rtp_packets(), so the two can check each
// other: units that fit share STAP-As greedily, a STAP-A of one is sent as a
// single NAL unit, a unit larger than the limit is fragmented into pieces of
// limit − 2 bytes (the last one shorter). Access-unit delimiters are not sent.
//
// NOTHING IS COPIED HERE. A payload is described as PIECES: the bytes this
// class makes (STAP-A sizes, FU-A headers) and ranges of the frame. The
// sender copies them into its packet buffer exactly once, encrypting on the
// way (srtp::Sender::protect_rtp_gather). The frame is shared by every viewer
// and never written to.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "h264/stats.h"  // kDefaultRtpPayload: 1200-byte packets − RTP header − SRTP tag
#include "media/frame.h"
#include "srtp/srtp.h"   // srtp::Piece

namespace wr::rtp {

using Piece = srtp::Piece;

enum class PayloadKind { Single, StapA, FuA };

// One RTP payload, as pieces. Points into the frame and into its own `head`:
// valid until the next call to next() or begin(), and not copyable.
struct RtpPayload {
  PayloadKind kind = PayloadKind::Single;
  std::vector<Piece> pieces;
  std::vector<uint8_t> head;  // STAP-A header and sizes, or the FU-A indicator + header
  size_t size = 0;            // payload bytes, all pieces together
  bool last = false;          // the last payload of the frame: the RTP marker bit
  int nal_count = 0;          // NAL units it carries (whole or a piece)
  uint8_t nal_type = 0;       // single and FU-A: the NAL unit's type

  RtpPayload() = default;
  RtpPayload(const RtpPayload&) = delete;
  RtpPayload& operator=(const RtpPayload&) = delete;
};

class H264Packetizer {
 public:
  // `max_payload`: the largest RTP payload; at least 3 (an FU-A needs 2
  // header bytes and 1 data byte). Smaller values are raised to 3.
  explicit H264Packetizer(size_t max_payload = h264::kDefaultRtpPayload);

  // Start on a frame. It must stay alive while its payloads are used.
  void begin(const media::Frame& frame);
  // The next payload of the frame; false when the frame is done.
  bool next(RtpPayload& out);

  size_t max_payload() const { return max_; }

 private:
  bool sendable(size_t i) const;  // not an AUD, not empty
  size_t next_sendable(size_t i) const;
  const media::Frame* frame_ = nullptr;
  size_t max_;
  size_t nal_ = 0;       // next NAL unit (index into frame_->nals)
  size_t fu_done_ = 0;   // bytes of the current NAL's payload already sent in FU-As
};

}  // namespace wr::rtp
