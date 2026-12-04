#include "srtp/replay.h"

namespace wr::srtp {

bool IndexWindow::estimate(uint16_t seq, uint64_t& index) const {
  if (!started_) {  // the first packet: ROC 0, and it defines s_l
    index = seq;
    return true;
  }
  const uint32_t roc = this->roc();
  const uint16_t s_l = uint16_t(highest_ & 0xffff);
  int64_t v = roc;  // RFC 3711 Appendix A, literally
  if (s_l < 32768) {
    if (int32_t(seq) - int32_t(s_l) > 32768) v = int64_t(roc) - 1;
  } else {
    if (int32_t(s_l) - 32768 > int32_t(seq)) v = int64_t(roc) + 1;
  }
  if (v < 0) return false;
  index = (uint64_t(v) << 16) | seq;
  return true;
}

bool IndexWindow::seen(uint64_t index) const {
  uint64_t pos = index % kWindow;
  return (bits_[pos / 64] >> (pos % 64)) & 1;
}

IndexWindow::Check IndexWindow::check(uint64_t index) const {
  if (!started_ || index > highest_) return Check::New;
  if (highest_ - index >= kWindow) return Check::TooOld;
  return seen(index) ? Check::Duplicate : Check::New;
}

void IndexWindow::accept(uint64_t index) {
  if (!started_ || index > highest_) {
    // Moving forward: the positions between the old highest and the new one
    // are packets not (yet) seen — clear them. A jump of a whole window or
    // more clears everything.
    uint64_t from = started_ ? highest_ + 1 : index;
    if (!started_ || index - highest_ >= kWindow) {
      for (uint64_t& w : bits_) w = 0;
    } else {
      for (uint64_t i = from; i < index; i++) {
        uint64_t pos = i % kWindow;
        bits_[pos / 64] &= ~(uint64_t(1) << (pos % 64));
      }
    }
    highest_ = index;
    started_ = true;
  }
  uint64_t pos = index % kWindow;
  bits_[pos / 64] |= uint64_t(1) << (pos % 64);
}

}  // namespace wr::srtp
