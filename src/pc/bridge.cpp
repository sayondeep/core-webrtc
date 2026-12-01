#include "pc/bridge.h"

#include "pc/wire.h"

namespace wr::pc {

// ---------------------------------------------------------------- with the streamer

BridgeSignaling::BridgeSignaling(link::Link& link) : link_(link) {
  link_.on_frame = [this](const Bytes& frame) {
    std::string error;
    auto m = decode(frame, &error);
    if (!m) return log("frame from the signaling side ignored: " + error);
    if (on_message) on_message(*m);  // -> the real streamer
  };
  // Each time the link comes up, announce that a streamer is here and listening.
  link_.on_state = [this](bool up) {
    log(up ? "link up: telling the signaling side we are ready" : "link down");
    if (!up) return;
    Message ready;
    ready.type = MessageType::Ready;
    link_.send(encode(ready));
  };
}

void BridgeSignaling::send(const Message& m) {
  // No holding here: with the link down, nobody can reach the viewer anyway.
  if (!link_.send(encode(m))) log(std::string(type_name(m.type)) + " not sent: link down");
}

// ---------------------------------------------------------------- with the signaling part

BridgeStreamer::BridgeStreamer(link::Link& link) : link_(link) {
  link_.on_frame = [this](const Bytes& frame) {
    std::string error;
    auto m = decode(frame, &error);
    if (!m) return log("frame from the streamer ignored: " + error);
    if (m->type == MessageType::Ready) return became_ready();  // for us, not for the viewer
    if (on_message) on_message(*m);  // -> the real signaling part -> the viewer
  };
  link_.on_state = [this](bool up) {
    if (up) return;  // up is not enough: wait for "ready"
    if (ready_) {
      ready_ = false;
      log("link down: the streamer is gone");
      if (on_ready) on_ready(false);
    }
  };
}

void BridgeStreamer::set_ice_servers(std::vector<ice::StunServer> servers, ice::TransportPolicy policy) {
  ice_servers_.type = MessageType::IceServers;
  ice_servers_.stun_servers = std::move(servers);
  ice_servers_.policy = policy;
  have_ice_servers_ = true;
  if (ready_) link_.send(encode(ice_servers_));
}

void BridgeStreamer::became_ready() {
  ready_ = true;
  log("the streamer is ready" + (held_.empty() ? std::string() : "; passing on " + std::to_string(held_.size()) + " held message(s)"));
  // Order matters: the ICE servers must be there before the offer that uses them.
  if (have_ice_servers_) link_.send(encode(ice_servers_));
  std::vector<Message> held = std::move(held_);
  held_.clear();
  for (const Message& m : held) link_.send(encode(m));
  if (on_ready) on_ready(true);
}

void BridgeStreamer::handle(const Message& m) {
  if (ready_ && link_.send(encode(m))) return;

  // Not ready. What is worth keeping?
  switch (m.type) {
    case MessageType::Bye:
      // The viewer gave up before the streamer woke: nothing to start.
      if (!held_.empty()) log("bye while holding: the held session is dropped");
      held_.clear();
      return;
    case MessageType::Offer:
    case MessageType::RequestOffer:
      held_.clear();  // a new session attempt replaces an older held one
      [[fallthrough]];
    case MessageType::Candidate:
    case MessageType::EndOfCandidates:
      if (held_.size() >= kMaxHeld) return log(std::string(type_name(m.type)) + " dropped: too many held messages");
      held_.push_back(m);
      log(std::string("streamer not ready: holding ") + type_name(m.type));
      if (m.type == MessageType::Offer || m.type == MessageType::RequestOffer)
        if (on_need_streamer) on_need_streamer();
      return;
    default:
      return;  // an answer without a running streamer has no session to belong to
  }
}

}  // namespace wr::pc
