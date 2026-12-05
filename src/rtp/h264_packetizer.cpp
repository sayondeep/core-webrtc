// rtp/h264_packetizer.cpp — see h264_packetizer.h. Step 30b.

#include "rtp/h264_packetizer.h"

#include "h264/nal.h"

namespace wr::rtp {

namespace {
constexpr uint8_t kStapA = 24, kFuA = 28;
}

H264Packetizer::H264Packetizer(size_t max_payload) : max_(max_payload < 3 ? 3 : max_payload) {}

void H264Packetizer::begin(const media::Frame& frame) {
  frame_ = &frame;
  nal_ = next_sendable(0);
  fu_done_ = 0;
}

bool H264Packetizer::sendable(size_t i) const {
  const media::NalRange& n = frame_->nals[i];
  // An access-unit delimiter is never sent over RTP: the marker bit already
  // ends the frame (RFC 6184 §5.1 allows it; no sender does).
  return n.size > 0 && n.type != h264::kNalAud;
}

size_t H264Packetizer::next_sendable(size_t i) const {
  while (i < frame_->nals.size() && !sendable(i)) i++;
  return i;
}

bool H264Packetizer::next(RtpPayload& out) {
  if (!frame_ || nal_ >= frame_->nals.size()) return false;
  const uint8_t* data = frame_->data.data();
  const std::vector<media::NalRange>& nals = frame_->nals;
  out.pieces.clear();
  out.head.clear();
  out.head.reserve(max_);  // never reallocates while pieces point into it: head is at most one payload
  out.size = 0;
  out.nal_count = 0;

  const media::NalRange& n = nals[nal_];
  const uint8_t* nal = data + n.offset;

  if (n.size > max_) {
    // ---- FU-A: the next piece of a large NAL unit.
    const size_t payload = n.size - 1;  // without its header byte
    const size_t room = max_ - 2;
    const size_t take = payload - fu_done_ < room ? payload - fu_done_ : room;
    const bool start = fu_done_ == 0, end = fu_done_ + take == payload;
    out.head.push_back(uint8_t((nal[0] & 0xe0) | kFuA));                                    // F, NRI | 28
    out.head.push_back(uint8_t((start ? 0x80 : 0) | (end ? 0x40 : 0) | (nal[0] & 0x1f)));   // S E R | type
    out.pieces.push_back({out.head.data(), 2});
    out.pieces.push_back({nal + 1 + fu_done_, take});
    out.size = 2 + take;
    out.kind = PayloadKind::FuA;
    out.nal_type = uint8_t(nal[0] & 0x1f);
    out.nal_count = 1;
    fu_done_ += take;
    if (end) {
      fu_done_ = 0;
      nal_ = next_sendable(nal_ + 1);
    }
    out.last = nal_ >= nals.size();
    return true;
  }

  // ---- Fits: gather it and the units after it that still fit into a STAP-A.
  size_t end = nal_, bytes = 1;  // 1: the STAP-A header byte
  int count = 0;
  for (size_t i = nal_; i < nals.size(); i = next_sendable(i + 1)) {
    if (nals[i].size > max_ || bytes + 2 + nals[i].size > max_) break;
    bytes += 2 + nals[i].size;
    count++;
    end = next_sendable(i + 1);
  }

  if (count <= 1) {
    // ---- Single NAL unit packet: alone (nothing else fits beside it, or it
    // fits only without the 3 bytes of STAP-A overhead).
    out.pieces.push_back({nal, n.size});
    out.size = n.size;
    out.kind = PayloadKind::Single;
    out.nal_type = n.type;
    out.nal_count = 1;
    nal_ = next_sendable(nal_ + 1);
    out.last = nal_ >= nals.size();
    return true;
  }

  // ---- STAP-A: header byte, then size + unit for each. Its NRI is the
  // largest of the units' NRIs (RFC 6184 §5.7: "MUST be the maximum").
  out.head.push_back(0);  // filled in below
  out.pieces.push_back({out.head.data(), 1});
  uint8_t nri = 0;
  for (size_t i = nal_; i < end; i = next_sendable(i + 1)) {
    const media::NalRange& u = nals[i];
    const uint8_t* unit = data + u.offset;
    if ((unit[0] & 0x60) > nri) nri = uint8_t(unit[0] & 0x60);
    size_t at = out.head.size();
    out.head.push_back(uint8_t(u.size >> 8));
    out.head.push_back(uint8_t(u.size));
    out.pieces.push_back({out.head.data() + at, 2});
    out.pieces.push_back({unit, u.size});
  }
  out.head[0] = uint8_t(nri | kStapA);
  out.size = bytes;
  out.kind = PayloadKind::StapA;
  out.nal_type = kStapA;
  out.nal_count = count;
  nal_ = end;
  out.last = nal_ >= nals.size();
  return true;
}

}  // namespace wr::rtp
