// media/frame.cpp — see frame.h. Step 30a.

#include "media/frame.h"

#include "h264/nal.h"

namespace wr::media {

FramePtr make_h264_frame(Bytes annex_b, int64_t capture_us, uint32_t index) {
  auto f = std::make_shared<Frame>();
  f->kind = MediaKind::Video;
  f->codec = Codec::H264;
  f->capture_us = capture_us;
  f->index = index;
  f->data = std::move(annex_b);
  // Step 27's scanner, once per frame: every sink formats from these ranges.
  for (const h264::NalUnit& n : h264::split_annex_b(f->data.data(), f->data.size())) {
    if (n.size == 0) continue;
    f->nals.push_back({uint32_t(n.offset), uint32_t(n.size), uint8_t(n.type())});
    if (n.type() == h264::kNalIdr) f->keyframe = true;
  }
  return f;  // shared_ptr<Frame> -> shared_ptr<const Frame>: from here on, read-only
}

}  // namespace wr::media
