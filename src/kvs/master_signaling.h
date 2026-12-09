// master_signaling.h — the signaling PART of a KVS master (Step R5a).
//
// pc/parts.h splits a WebRTC device in two: a signaling part that knows who is
// calling, and a streaming part that does the WebRTC work. Matter was one
// signaling part (Step 39), the WebSocket harness another. This is the third:
// the KVS signaling channel. It only translates and keeps one small table:
//
//   KVS says                               the streamer hears (pc::Message)
//   SDP_OFFER from viewer V                Offer {session N, sdp}      (N: new, ours)
//   ICE_CANDIDATE from V                   Candidate {session N, ...}
//   ICE_CANDIDATE with "" from V           EndOfCandidates {session N}
//   SDP_OFFER from V again (a new try)     Bye {session N, Replaced}, then Offer {session M}
//
//   the streamer says                      KVS hears
//   Answer {session N, sdp}                SDP_ANSWER to V
//   Candidate {session N, ...}             ICE_CANDIDATE to V
//   Bye {session N, reason}                nothing (KVS has no "bye"): V's row is removed
//
// The table is viewer id <-> session id. A KVS viewer names itself with a
// client id (the RainMaker app: a UUID per call); our streamer names sessions
// with a small number (pc::SessionId), one per CALL ATTEMPT, so a late message
// for an old attempt can never reach a new one.
//
// Candidates may arrive BEFORE the offer they belong to (measured, Step R5c:
// the RainMaker CLI's viewer trickled 5 of its 6 candidates 10-40 ms ahead of
// its SDP_OFFER; the service does not keep the order). They are held per
// viewer, a few and for a short time, and handed over right after its offer.
//
// No network here: texts come in already parsed (kvs::Incoming) and leave
// through send_text. The same object is driven by a real channel on the camera
// and by plain calls in the tests. On the signaling side: no WebRTC code.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "kvs/messages.h"
#include "pc/parts.h"

namespace wr::kvs {

class MasterSignaling : public pc::Signaling {
 public:
  // One text for the channel's WebSocket. False: not sent (the channel is down).
  std::function<bool(const std::string& text)> send_text;
  std::function<void(const std::string& line)> on_log;

  // A message from the channel. Offers, answers and candidates are handled
  // here; the service's own notices (GO_AWAY, ...) are the caller's.
  // `now_ms`: any steady clock in ms, used only to age candidates held for an
  // offer that has not come yet.
  void handle(const Incoming& m, int64_t now_ms = 0);

  // Candidates held for viewers whose offer has not arrived (all viewers).
  size_t held_candidates() const;

  // Limits for early candidates: per viewer, how many viewers, and how long.
  static constexpr size_t kMaxHeldPerViewer = 16;
  static constexpr size_t kMaxHeldViewers = 8;
  static constexpr int64_t kHoldMs = 10000;

  // pc::Signaling: a message from the streamer for a viewer.
  void send(const pc::Message& m) override;

  size_t session_count() const { return viewer_of_.size(); }
  // "" if the session is unknown (ended).
  std::string viewer_of(pc::SessionId id) const;

 private:
  pc::SessionId allocate();
  void forget(pc::SessionId id);
  void deliver_candidate(pc::SessionId id, const Incoming& m);
  void log(const std::string& line) const {
    if (on_log) on_log(line);
  }

  std::map<pc::SessionId, std::string> viewer_of_;   // live sessions
  std::map<std::string, pc::SessionId> session_of_;  // a viewer's current attempt
  pc::SessionId next_ = 1;                           // 0 is "the default session": skipped
  struct Held {
    int64_t since_ms = 0;  // when the first one arrived
    std::vector<Incoming> candidates;
  };
  std::map<std::string, Held> held_;                 // viewer -> candidates that came before its offer
};

}  // namespace wr::kvs
