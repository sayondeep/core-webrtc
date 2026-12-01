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

#pragma once

#include <functional>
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

  std::function<void(const std::string&)> on_log;

 private:
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }
  link::Link& link_;
};

// Lives with the real SIGNALING part; stands in for the streamer.
class BridgeStreamer : public Streamer {
 public:
  explicit BridgeStreamer(link::Link& link);

  void handle(const Message& m) override;  // viewer -> (link) -> streamer

  // The ICE servers and policy to give the streamer each time it becomes ready.
  void set_ice_servers(std::vector<ice::StunServer> servers, ice::TransportPolicy policy);

  bool streamer_ready() const { return ready_; }
  size_t held() const { return held_.size(); }

  // A viewer wants a session but the streamer is not ready: wake it / start it.
  std::function<void()> on_need_streamer;
  std::function<void(bool ready)> on_ready;
  std::function<void(const std::string&)> on_log;

  static constexpr size_t kMaxHeld = 32;  // one offer and its candidates fit many times over

 private:
  void became_ready();
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }
  link::Link& link_;
  bool ready_ = false;
  std::vector<Message> held_;
  Message ice_servers_;
  bool have_ice_servers_ = false;
};

}  // namespace wr::pc
