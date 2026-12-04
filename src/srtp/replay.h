// srtp/replay.h — which packet is this, and have we seen it before? (Step 22)
//
// THE PACKET INDEX (RFC 3711 §3.3.1). The RTP sequence number is 16 bits: at
// 350 packets a second (1080p30 video) it wraps after about three minutes. A
// counter that wraps cannot be part of the AES-CM IV — after the wrap the same
// IV would come back. So SRTP counts the wraps in a ROLLOVER COUNTER (ROC) and
// uses the 48-bit index
//
//     index = ROC * 65536 + SEQ
//
// The ROC is NEVER SENT. Each end keeps its own and must get it right: a wrong
// ROC gives a wrong IV and a wrong tag, and the packet is lost.
//
// GUESSING THE ROC (RFC 3711 Appendix A). From the highest index so far
// (ROC and s_l = its SEQ) and a packet's SEQ, take whichever of ROC - 1, ROC,
// ROC + 1 puts the packet closest to s_l:
//
//     s_l < 32768:  SEQ - s_l > 32768  -> ROC - 1  (a late packet from before the wrap)
//     s_l >= 32768: s_l - 32768 > SEQ  -> ROC + 1  (the sequence number has wrapped)
//     otherwise                        -> ROC
//
// This works while packets are less than 32768 apart — far more than any
// reordering or loss a call survives.
//
// THE FIRST PACKET. The receiver takes ROC = 0 and s_l = its SEQ. That is
// only right if the sender's first ROC was 0 AND the first packet that
// arrives is not from after a wrap. Hence the rule senders follow (Chrome, and
// our sender in Step 30): start the sequence number at a random value BELOW
// 32768, so it cannot wrap in the first half of its range.
//
// REPLAY PROTECTION (RFC 3711 §3.3.2). Someone on the path can record a
// packet and send it again later: it is perfectly authentic. The receiver
// remembers which of the last kWindow indices it accepted (one bit each) and
// drops a second copy, or anything older than the window. The window moves
// only AFTER a packet passed its tag check, so forged packets cannot push it.
//
// THE SENDER KEEPS A WINDOW TOO. One index protected twice with DIFFERENT
// payloads uses one keystream for both, and ciphertext XOR ciphertext =
// plaintext XOR plaintext (session_keys.h). Resending the IDENTICAL packet
// would be harmless (same bytes in, same bytes out), but the sender cannot
// cheaply tell the two cases apart — so ours refuses any index it has used.
// That is stricter than needed: libsrtp has an option (allow_repeat_tx) for
// senders that resend a packet under its old sequence number, which libwebrtc
// does for NACK when no RTX stream was negotiated. We will retransmit only on
// an RTX stream, with new sequence numbers (RFC 4588, Step 33).

#pragma once

#include <cstddef>
#include <cstdint>

namespace wr::srtp {

class IndexWindow {
 public:
  // RFC 3711 asks for at least 64; libsrtp's default is 128; libwebrtc sets 1024
  // on its SRTP sessions. Wide, because packets arrive late: reordering on the
  // path, and resends under their old SEQ from peers without RTX. A bit each.
  static constexpr uint64_t kWindow = 1024;

  enum class Check { New, Duplicate, TooOld };

  bool started() const { return started_; }
  uint64_t highest() const { return highest_; }  // the highest index accepted
  uint32_t roc() const { return uint32_t(highest_ >> 16); }

  // RTP: the full 48-bit index for this sequence number (Appendix A). False when
  // it would be from before ROC 0 — a packet older than the stream itself.
  bool estimate(uint16_t seq, uint64_t& index) const;

  // Would this index be accepted? Changes nothing.
  Check check(uint64_t index) const;
  // Record an index as used: after the tag matched (receiver), or after the
  // packet was protected (sender). Only for an index that check() called New.
  void accept(uint64_t index);

 private:
  bool seen(uint64_t index) const;  // index in the window

  bool started_ = false;
  uint64_t highest_ = 0;
  // Bit d of the window = index highest_ - d was accepted (d = 0 .. kWindow-1),
  // as a ring: bit d of the window lives at position (highest_ - d) % kWindow.
  uint64_t bits_[kWindow / 64] = {};
};

}  // namespace wr::srtp
