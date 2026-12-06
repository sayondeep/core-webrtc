// media/frame.h — one encoded frame, as every part of the system sees it (Step 30a).
//
// Where frames come from and where they go:
//
//   camera + hardware encoder ─┐                        ┌─> WebRTC viewer 1 (RTP, Step 30b)
//   our encoder (Step 28) ─────┼─> Frame ─> frame bus ──┼─> WebRTC viewer N
//   an .h264 file ─────────────┘                        ├─> pre-roll ring   (Push AV)
//                                                       └─> CMAF muxer      (Push AV)
//
// A frame is:
//   - the encoded bytes (H.264: Annex B, exactly as the encoder wrote them)
//   - keyframe or not: decoding can start here (an IDR for H.264)
//   - the CAPTURE time: when the camera took the picture, in microseconds of
//     the monotonic platform clock. Not when it was encoded or sent: RTP
//     timestamps (Step 31), audio/video sync (Step 44) and the recorder's
//     timeline all derive from it, and only the capture time is the same for
//     every sink.
//   - its NAL units, found once here, so neither the RTP packetiser nor the
//     MP4 muxer scans for start codes again.
//
// IMMUTABLE and SHARED: a FramePtr is a reference-counted pointer to a const
// Frame. Ten viewers and a recorder hold the same bytes; the frame is freed
// when the last one lets go. Nobody may change it: each viewer has its own
// SRTP key, so encryption reads from the frame and writes into that viewer's
// packet (Step 30b), never in place.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "core/bytes.h"

namespace wr::media {

enum class MediaKind : uint8_t { Video, Audio };
enum class Codec : uint8_t { H264, Opus };

// One NAL unit inside Frame::data: the header byte is data[offset].
struct NalRange {
  uint32_t offset = 0;
  uint32_t size = 0;  // header + payload, without the start code
  uint8_t type = 0;   // nal_unit_type (5 = IDR slice, 7 = SPS, 8 = PPS, ...)
};

struct Frame {
  MediaKind kind = MediaKind::Video;
  Codec codec = Codec::H264;
  bool keyframe = false;
  int64_t capture_us = 0;  // platform::now_us() when the picture was taken
  // Counts the pictures a source has taken, from 0. A gap means pictures were
  // dropped. Before the encoder (EncoderSource under load) that is harmless:
  // the stream stays decodable. An encoded frame lost AFTER the encoder breaks
  // the decoder's chain until the next keyframe.
  uint32_t index = 0;
  Bytes data;
  std::vector<NalRange> nals;

  const NalRange* find_nal(uint8_t type) const {
    for (const NalRange& n : nals)
      if (n.type == type) return &n;
    return nullptr;
  }
};

using FramePtr = std::shared_ptr<const Frame>;

// Wraps an Annex B access unit (one frame from an encoder or a file) as a
// Frame: finds its NAL units, and calls it a keyframe if one is an IDR slice.
FramePtr make_h264_frame(Bytes annex_b, int64_t capture_us, uint32_t index);

}  // namespace wr::media
