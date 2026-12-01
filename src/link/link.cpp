#include "link/link.h"

namespace wr::link {

Bytes add_frame_header(const Bytes& frame) {
  ByteWriter w;
  w.u32(uint32_t(frame.size()));
  w.bytes(frame.data(), frame.size());
  return w.buffer();
}

bool FrameReader::feed(const uint8_t* data, size_t len, const std::function<void(const Bytes&)>& on_frame) {
  buf_.insert(buf_.end(), data, data + len);
  for (;;) {
    if (buf_.size() < 4) return true;  // the length itself has not fully arrived
    size_t n = size_t(buf_[0]) << 24 | size_t(buf_[1]) << 16 | size_t(buf_[2]) << 8 | buf_[3];
    // Checked BEFORE waiting for the body: a wrong length must not make us
    // buffer megabytes.
    if (n > kMaxFrame) return false;
    if (buf_.size() < 4 + n) return true;  // body still arriving
    Bytes frame(buf_.begin() + 4, buf_.begin() + 4 + long(n));
    buf_.erase(buf_.begin(), buf_.begin() + 4 + long(n));
    on_frame(frame);
  }
}

// ---------------------------------------------------------------- InProcessLink

InProcessLink::~InProcessLink() {
  *alive_ = false;
  if (other_) {
    other_->other_ = nullptr;
    other_->up_ = false;
  }
}

void InProcessLink::pair(InProcessLink& a, InProcessLink& b) {
  a.other_ = &b;
  b.other_ = &a;
}

void InProcessLink::set_up(bool up) {
  for (InProcessLink* end : {this, other_}) {
    if (!end || end->up_ == up) continue;
    end->up_ = up;
    if (end->on_state) end->on_state(up);
  }
}

bool InProcessLink::send(const Bytes& frame) {
  if (!up_ || !other_ || frame.size() > kMaxFrame) return false;
  InProcessLink* to = other_;
  std::shared_ptr<bool> alive = to->alive_;
  to->loop_.add_timer(0, [to, alive, frame] {
    if (*alive && to->up_ && to->on_frame) to->on_frame(frame);
  });
  return true;
}

}  // namespace wr::link
