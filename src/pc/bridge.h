// pc/bridge.h — the SPLIT flavour: each part gets a stand-in for the other.
//
//   signaling program / chip                        streaming program / chip
//   ┌───────────────┐   ┌────────────────┐   link   ┌─────────────────┐   ┌───────────────┐
//   │ WsSignaling   │◄─►│ BridgeStreamer │◄════════►│ BridgeSignaling │◄─►│ LocalStreamer │
//   │ (real)        │   │ (stand-in)     │  frames  │ (stand-in)      │   │ (real)        │
//   └───────────────┘   └────────────────┘          └─────────────────┘   └───────────────┘
//
// The real signaling part thinks it talks to a Streamer; the real streamer
// thinks it talks to a Signaling. Both stand-ins do the same simple thing:
// Message -> bytes (pc/wire.h) -> link, and back. Wiring is the same
// pc::connect() as in the "together" flavour.
//
// What the split adds — both things a product with a sleeping camera chip needs:
//
//   READY       The streamer may not be running when a viewer calls (not
//               started yet; on hardware: in deep sleep). So:
//                 - when the link comes up, the streaming side says "ready"
//                 - until then the signaling side HOLDS what the viewer sent
//                   (the offer and its candidates) and calls on_need_streamer —
//                   on hardware: "wake the P4"
//                 - on "ready" it sends the ICE servers, then what it held
//   ICE SERVERS They come from the outside world (cloud service, Matter
//               command), so the signaling side owns them and passes them on.
//
// When the link drops during a call, the call goes on: media never used the
// link. Signaling is only needed to START a session; if the viewer leaves
// meanwhile, ICE consent (Step 17) ends it.
//
// Step 38 — SEVERAL SESSIONS, and a part that RESTARTS:
//
//   PER SESSION Holding is per session: a new offer from viewer A replaces
//               only A's held messages, never B's. Held candidates and byes
//               of a session that is already running (the link bounced) are
//               kept too, so they still arrive.
//   EPOCH       Each bridge picks a random number when it starts and says it
//               every time the link comes up (Ready from the streaming side,
//               Hello as the answer). The same number as last time: only the
//               link bounced, both sides still agree on the sessions. A new
//               number: the other PROGRAM restarted and forgot everything —
//                 streamer restarted   -> each of its sessions gets a Bye
//                                         towards the viewer (reason Failed)
//                 signaling restarted  -> each session it left behind gets a
//                                         Bye towards the streamer, which
//                                         frees the viewer slot
//               To know which sessions to end, both bridges keep the set of
//               sessions that crossed the link and have not ended (a Bye in
//               either direction).

#pragma once

#include <functional>
#include <set>
#include <string>
#include <vector>

#include "link/link.h"
#include "pc/parts.h"

namespace wr::pc {

// Lives with the real STREAMER; stands in for the signaling part.
class BridgeSignaling : public Signaling {
 public:
  explicit BridgeSignaling(link::Link& link);

  void send(const Message& m) override;  // streamer -> (link) -> viewer

  // Said in Ready: how many sessions the streamer serves at once (0: not said).
  void set_max_sessions(uint8_t n) { max_sessions_ = n; }
  uint32_t epoch() const { return epoch_; }
  size_t sessions() const { return sessions_.size(); }  // live sessions seen crossing the link

  std::function<void(const std::string&)> on_log;

  static constexpr size_t kMaxTracked = 64;

 private:
  void hello(uint32_t epoch);
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }
  link::Link& link_;
  uint32_t epoch_;              // ours, random, for this run of the program
  uint32_t peer_epoch_ = 0;     // the signaling side's, from its last Hello (0: none yet)
  uint8_t max_sessions_ = 0;
  std::set<SessionId> sessions_;
};

// Lives with the real SIGNALING part; stands in for the streamer.
class BridgeStreamer : public Streamer {
 public:
  explicit BridgeStreamer(link::Link& link);

  void handle(const Message& m) override;  // viewer -> (link) -> streamer

  // The ICE servers and policy to give the streamer each time it becomes ready.
  void set_ice_servers(std::vector<ice::StunServer> servers, ice::TransportPolicy policy);

  bool streamer_ready() const { return ready_; }
  size_t held() const { return held_.size(); }  // all sessions together
  size_t held(SessionId s) const;
  size_t sessions() const { return sessions_.size(); }  // live sessions seen crossing the link
  uint8_t max_sessions() const { return max_sessions_; }  // from the last Ready (0: not said)
  uint32_t epoch() const { return epoch_; }

  // A viewer wants a session but the streamer is not ready: wake it / start it.
  std::function<void()> on_need_streamer;
  std::function<void(bool ready)> on_ready;
  std::function<void(const std::string&)> on_log;

  // One offer and its candidates fit easily; a stuck viewer cannot fill everything.
  static constexpr size_t kMaxHeldSessions = 8;
  static constexpr size_t kMaxHeldPerSession = 16;
  static constexpr size_t kMaxTracked = 64;

 private:
  void became_ready(const Message& ready);
  bool forward(const Message& m);  // over the link; tracks the session
  void drop_held(SessionId s);
  bool held_starts_session(SessionId s) const;  // its first held message is an Offer / RequestOffer
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }
  link::Link& link_;
  bool ready_ = false;
  uint32_t epoch_;                // ours, random, for this run of the program
  uint32_t streamer_epoch_ = 0;   // from the streamer's last Ready (0: none yet)
  uint8_t max_sessions_ = 0;
  std::vector<Message> held_;     // in arrival order, all sessions mixed
  std::set<SessionId> sessions_;
  Message ice_servers_;
  bool have_ice_servers_ = false;
};

}  // namespace wr::pc
