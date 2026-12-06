// rtp/keyframe_requests.h — when a viewer asks for a keyframe, and when NOT to obey (Step 33).
//
// WHY A VIEWER ASKS. Every P-frame is built on the one before it. One lost
// packet and the receiver's picture is wrong, and stays wrong for every frame
// after it, until a frame that needs nothing before it: a keyframe (IDR).
// Waiting for the next scheduled one takes a GOP (2 s with our encoder; 4-10 s
// is common on cameras). So the receiver asks, in RTCP:
//
//   PLI  Picture Loss Indication (RFC 4585 §6.3.1, PSFB FMT 1):
//        "I lost part of the picture." The sender decides what to do; for
//        H.264 that is a keyframe. Chrome sends it when its decoder breaks.
//   FIR  Full Intra Request (RFC 5104 §4.3.1, PSFB FMT 4): "Send a keyframe."
//        Older, used by some gateways and MCUs; numbered, so a repeat is
//        not a new request.
//
// Both only arrive if our SDP said we accept them: a=rtcp-fb:<pt> nack pli
// and a=rtcp-fb:<pt> ccm fir (until Step 33 we listed nothing, and Chrome,
// though it saw loss, never asked).
//
// WHY NOT OBEY EVERY ONE. A keyframe is ~10× a P-frame (Step 29: ~136 packets
// at 1080p). On a lossy link, obeying blindly makes it worse: a burst of
// keyframes, more loss, more requests. Three rules, each with its reason:
//
//   1. ALREADY COMING. A request was passed on and the keyframe has not been
//      sent yet: nothing to do (an encoder works one picture at a time).
//
//   2. STALE. A request that reaches us before our last keyframe could have
//      reached the viewer was sent BEFORE the viewer had it: that keyframe
//      answers it. "Could have reached": its last packet leaves the pacer
//      (the queue ahead of it at the pacing rate), then half an RTT out,
//      and the request half an RTT back:
//
//          keyframe's last packet leaves ───────► viewer has it
//                     │◄──── RTT (Step 32) ────►│ any request arriving
//                                                 later is about a NEW loss
//
//      (libwebrtc's receiver also repeats PLI at most once per RTT; this is
//      the sender's half of the same idea.)
//
//   3. NOT TOO OFTEN. At most one keyframe per `min_interval_ms` (300 ms,
//      as libwebrtc's kMinKeyframeSendIntervalMs). A request within that
//      time is not dropped but DEFERRED to the end of the interval — unless a
//      keyframe went out meanwhile, which answers it.
//
// One object per viewer. Several viewers share one source (Step 38): each
// limits its own requests; the source turns two requests before its next
// picture into one keyframe, and every viewer sees that keyframe pass.

#pragma once

#include <cstdint>
#include <functional>

#include "core/loop.h"

namespace wr::rtp {

class KeyframeRequests {
 public:
  struct Config {
    int64_t min_interval_ms = 300;
    // A request passed on but no keyframe seen after this long (a source
    // that ignores requests, a stopped stream): stop waiting for it.
    int64_t give_up_ms = 2000;
  };
  enum class Outcome {
    Forwarded,      // passed on to the source now
    Deferred,       // will be passed on at the end of the minimum interval
    AlreadyComing,  // a keyframe is already on its way (rule 1, or one is deferred)
    Stale,          // sent before our last keyframe could have arrived (rule 2)
  };
  using ForwardFn = std::function<void()>;  // ask the source (FrameBus::request_keyframe)

  KeyframeRequests(EventLoop& loop, Config config, ForwardFn forward);
  ~KeyframeRequests();
  KeyframeRequests(const KeyframeRequests&) = delete;
  KeyframeRequests& operator=(const KeyframeRequests&) = delete;

  // A viewer asked (PLI, FIR, joining a running stream). rtt_ms: the
  // viewer's round-trip time from RTCP, < 0 if not known yet.
  Outcome request(int64_t rtt_ms);
  // A keyframe was handed to the network: its last packet leaves the pacer
  // in `leaves_in_ms`. Called for every keyframe, asked for or not.
  void keyframe_sent(int64_t leaves_in_ms);

  struct Counters {
    uint64_t requests = 0, forwarded = 0, deferred = 0, already_coming = 0, stale = 0;
    uint64_t keyframes = 0;   // keyframes seen leaving
    uint64_t gave_up = 0;
    // From passing a request on to the keyframe being handed to the network:
    // the source's reaction time (the next picture, for an encoder).
    int64_t last_response_ms = -1, max_response_ms = -1;
  };
  const Counters& counters() const { return counters_; }
  static const char* outcome_name(Outcome o);

 private:
  void forward(int64_t now);

  EventLoop& loop_;
  Config cfg_;
  ForwardFn forward_;
  Counters counters_;
  bool wanted_ = false;           // forwarded, keyframe not seen yet
  int64_t wanted_since_ms_ = 0;
  bool have_forwarded_ = false;
  int64_t last_forwarded_ms_ = 0;
  bool have_keyframe_ = false;
  int64_t keyframe_leaves_ms_ = 0;  // when the last keyframe's last packet leaves
  int64_t keyframe_sent_ms_ = 0;    // when it was handed over
  EventLoop::TimerId timer_ = 0;
  bool deferred_ = false;
  int64_t deferred_since_ms_ = 0;
};

}  // namespace wr::rtp
