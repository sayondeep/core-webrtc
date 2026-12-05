// h264/stats.h — what an encoded stream will ask of the network (Step 29).
//
// Step 27 reads every frame; this adds up what matters for sending them:
//
//   - BITRATE, average and the worst 1-second window: a rate-controlled
//     encoder (CBR) keeps the window close to the average; constant quality
//     (CQP, CRF) lets it swing with the content.
//   - KEYFRAME SIZE against the other frames: an IDR is often 5–20 × a
//     P-frame and leaves as a burst of packets. That burst is why the sender
//     PACES (Step 31) and why a big keyframe after a PLI hurts.
//   - REORDERING: with B-frames the decoder holds frames back before showing
//     them (display order ≠ decoding order, pts ≠ dts). Every frame held is a
//     frame of delay, so real-time video sends none.
//   - RTP PACKETS per frame (RFC 6184, packetization-mode 1), counted the way
//     a sender cuts them (Step 30 does it for real):
//       NAL unit ≤ payload limit  -> one packet ("single NAL unit packet", §5.6),
//                                    or shared with its small neighbours (STAP-A, §5.7.1)
//       NAL unit >  payload limit -> fragments (FU-A, §5.8)
//
// Plain numbers, no WebRTC: wr_base, usable by the recorder and the tools.

#pragma once

#include <cstddef>
#include <vector>

#include "h264/access_unit.h"

namespace wr::h264 {

// The RTP payload limit our sender will use (Step 30), worked out from the
// packet size libwebrtc aims for:
//   1200-byte RTP packet  (fits any path's MTU, with room for VPNs and tunnels)
//     -  12  RTP header   (RFC 3550 §5.1)
//     -  10  SRTP authentication tag (HMAC-SHA1-80, Step 22)
//   = 1178 bytes of H.264 payload
constexpr size_t kDefaultRtpPayload = 1178;

// How one access unit leaves as RTP packets.
struct Packets {
  int single = 0;  // single NAL unit packets
  int stap_a = 0;  // aggregation packets (several small NAL units)
  int fu_a = 0;    // fragments of large NAL units
  int total() const { return single + stap_a + fu_a; }
};

// Counts the packets for one access unit with payloads of at most
// `max_payload` bytes. Small neighbours (SPS, PPS, short slices) are packed
// together greedily into STAP-As; a STAP-A holding just one unit is sent as a
// single NAL unit packet instead. `max_payload` must be at least 3.
Packets count_rtp_packets(const AccessUnit& au, size_t max_payload = kDefaultRtpPayload);

// The same rule for bare NAL unit sizes (header byte included); the tests use it.
Packets count_rtp_packets(const std::vector<size_t>& nal_sizes, size_t max_payload = kDefaultRtpPayload);

struct FrameStats {
  size_t bytes = 0;  // the access unit, start codes included
  bool idr = false;
  SliceType type = SliceType::I;
  int slices = 0;
  Packets packets;
};

struct StreamStats {
  std::vector<FrameStats> frames;  // pictures only, decoding order
  double fps = 0;                  // from the SPS, or the caller's
  double seconds = 0;
  size_t bytes = 0;  // all pictures (with the SPS/PPS/SEI sent alongside)
  double avg_kbps = 0;
  double peak_kbps = 0;  // the busiest window of one second (round(fps) frames)

  int keyframes = 0;
  double keyframe_interval = 0;  // average frames from one IDR to the next (0: fewer than 2)
  size_t largest_frame = 0;
  double avg_keyframe = 0;  // bytes
  double avg_other = 0;     // bytes, all non-IDR pictures
  double keyframe_ratio() const { return avg_other > 0 ? avg_keyframe / avg_other : 0; }

  // Frames the decoder must hold back before it may show the next one in
  // display order (what the SPS's max_num_reorder_frames promises at most).
  // 0 = shown as soon as decoded.
  int reorder_frames = 0;
  int max_slices = 0;

  size_t rtp_payload = 0;  // the limit the packet counts used
  double avg_packets = 0;  // per frame
  int max_packets = 0;     // the biggest burst: usually a keyframe
};

// Adds up a parsed stream (Step 27's analyze()). `fps` <= 0: use the SPS's
// VUI frame rate (30 if it has none).
StreamStats stream_stats(const Stream& s, size_t max_payload = kDefaultRtpPayload, double fps = 0);

}  // namespace wr::h264
