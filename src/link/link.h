// link/link.h — the LINK between the two parts: it moves frames, nothing more.
//
//     signaling part + bridge  <== frames ==>  bridge + streaming part
//
// A frame is "these bytes, as one piece". The link does not know what is in
// them (a pc::Message encoded by pc/wire.h); the bridges do not know what the
// link is made of. So the wire can change without touching anything above it:
//
//   InProcessLink   both ends in one program (tests; also proves the bridges
//                   without any socket)
//   TcpLink         a TCP connection — two terminals on one machine, or two
//                   machines on a network                        (link/tcp_link.h)
//   later           SDIO between ESP32-P4 and C6, UART / SPI between a Linux
//                   board and an ESP32
//
// A link can be DOWN (the other side is not running yet, asleep, or gone).
// Nothing is queued while it is down: send() returns false. Deciding what to
// keep for later is the bridge's job (pc/bridge.h), because only it knows
// which messages still matter.

#pragma once

#include <functional>
#include <memory>

#include "core/bytes.h"
#include "core/loop.h"

namespace wr::link {

constexpr size_t kMaxFrame = 128 * 1024;  // an SDP is at most 64 kB

class Link {
 public:
  virtual ~Link() = default;
  virtual bool send(const Bytes& frame) = 0;  // false: link down, or frame too big
  virtual bool up() const = 0;
  std::function<void(const Bytes&)> on_frame;  // one whole frame arrived
  std::function<void(bool up)> on_state;       // the link came up / went down
};

// ---------------------------------------------------------------------------
// Framing for byte-STREAM links (TCP, UART): a stream has no message borders,
// so each frame is sent as
//
//     length (u32, big-endian) | that many bytes
//
// and the reader cuts the stream back into frames. Bytes may arrive in any
// portions: half a length, three frames at once, ...
// ---------------------------------------------------------------------------
Bytes add_frame_header(const Bytes& frame);

class FrameReader {
 public:
  // Feed received bytes; `on_frame` is called for every complete frame.
  // Returns false when the stream is broken (a length above kMaxFrame): the
  // two ends have lost step and the connection must be dropped.
  bool feed(const uint8_t* data, size_t len, const std::function<void(const Bytes&)>& on_frame);
  void reset() { buf_.clear(); }

 private:
  Bytes buf_;
};

// ---------------------------------------------------------------------------
// Both ends in one program. Frames are delivered from the event loop, never
// from inside send() — like a real wire, where the answer cannot arrive before
// send() has returned.
// ---------------------------------------------------------------------------
class InProcessLink : public Link {
 public:
  explicit InProcessLink(EventLoop& loop) : loop_(loop) {}
  ~InProcessLink() override;

  // Join two ends. Both start DOWN; set_up(true) on either end raises both.
  static void pair(InProcessLink& a, InProcessLink& b);
  void set_up(bool up);

  bool send(const Bytes& frame) override;
  bool up() const override { return up_; }

 private:
  EventLoop& loop_;
  InProcessLink* other_ = nullptr;
  bool up_ = false;
  // Frames in flight hold a copy of this flag; the destructor clears it, so a
  // frame that arrives after its receiver is gone is simply dropped.
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace wr::link
