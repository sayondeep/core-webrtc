// rtp/h264_depacketizer.h — RTP packets back into H.264 frames (RFC 6184), Step 30b.
//
// The receiving side of h264_packetizer.h. Used now to check our own packets
// (every frame must come back byte for byte), later for video receive (B2).
//
// Packets must arrive in sequence-number order (a jitter buffer that reorders
// them is B2's job). A frame ends with the packet that has the MARKER bit.
// The output is Annex B, each NAL unit behind a 4-byte start code, ready for
// a decoder or a .h264 file.
//
// Loss: the sequence numbers show a gap. A NAL unit that was sent in FU-A
// pieces is useless without every piece — it is dropped, never handed on
// half-built (a decoder would show garbage, or crash). Whole units around it
// are kept; the frame is reported incomplete, and a real receiver would ask
// for it again (NACK, Step 34) or for a keyframe (PLI, Step 33).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "core/bytes.h"

namespace wr::rtp {

struct DepacketizedFrame {
  uint32_t timestamp = 0;
  Bytes annex_b;            // the NAL units that arrived whole
  int nal_units = 0;
  int packets = 0;
  bool keyframe = false;    // an IDR slice arrived
  bool complete = true;     // no packet missing inside the frame, nothing dropped
  bool gap_before = false;  // packets missing between the previous frame and this one
};

class H264Depacketizer {
 public:
  // A frame larger than this is refused: a sender that never sets the marker
  // (or an FU-A end bit) must not grow our buffers without limit. A 1080p
  // keyframe is ~150 kB at 4 Mbit/s; level 5.2's largest frame fits easily.
  static constexpr size_t kMaxFrameBytes = 4 * 1024 * 1024;

  // One RTP packet (header included, already decrypted). Returns true when it
  // completed a frame (its marker bit was set): `out` then holds that frame.
  bool push(const uint8_t* packet, size_t len, DepacketizedFrame& out);

  uint64_t frames() const { return frames_; }
  uint64_t frames_dropped() const { return frames_dropped_; }  // ended without a marker (new timestamp)
  uint64_t bad_packets() const { return bad_packets_; }        // not RTP, or a payload we cannot read
  const std::string& last_error() const { return last_error_; }

 private:
  void start_frame(uint32_t ts, bool gap);
  void append_nal(const uint8_t* nal, size_t size);
  bool bad(const char* why);

  bool have_seq_ = false;
  uint16_t last_seq_ = 0;
  bool in_frame_ = false;
  DepacketizedFrame cur_;
  Bytes fu_;               // the FU-A unit being rebuilt (with its header byte)
  bool fu_active_ = false;
  uint64_t frames_ = 0, frames_dropped_ = 0, bad_packets_ = 0;
  std::string last_error_;
};

}  // namespace wr::rtp
