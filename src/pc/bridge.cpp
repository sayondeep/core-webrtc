#include "pc/bridge.h"

#include "pc/wire.h"
#include "platform/platform.h"

namespace wr::pc {

// A random, non-zero number for this run of the program (0 means "not heard yet").
static uint32_t new_epoch() {
  uint32_t e = 0;
  while (e == 0) platform::fill_random(reinterpret_cast<uint8_t*>(&e), sizeof e);
  return e;
}

static bool about_a_session(MessageType t) {
  return t != MessageType::IceServers && t != MessageType::Ready && t != MessageType::Hello;
}

// Step 38: the sessions that are alive on the other side, as far as the
// messages crossing the link tell: a session begins with any message about it
// and ends with a Bye, whichever direction either one travels.
static void track(std::set<SessionId>& sessions, const Message& m, size_t max) {
  if (!about_a_session(m.type)) return;
  if (m.type == MessageType::Bye) sessions.erase(m.session);
  else if (sessions.size() < max) sessions.insert(m.session);
}

// ---------------------------------------------------------------- with the streamer

BridgeSignaling::BridgeSignaling(link::Link& link) : link_(link), epoch_(new_epoch()) {
  link_.on_frame = [this](const Bytes& frame) {
    std::string error;
    auto m = decode(frame, &error);
    if (!m) return log("frame from the signaling side ignored: " + error);
    if (m->type == MessageType::Hello) return hello(m->epoch);  // for us, not for the streamer
    track(sessions_, *m, kMaxTracked);
    if (on_message) on_message(*m);  // -> the real streamer
  };
  // Each time the link comes up, announce that a streamer is here and listening.
  link_.on_state = [this](bool up) {
    log(up ? "link up: telling the signaling side we are ready" : "link down");
    if (!up) return;
    Message ready;
    ready.type = MessageType::Ready;
    ready.epoch = epoch_;
    ready.max_sessions = max_sessions_;
    link_.send(encode(ready));
  };
}

// The signaling side answered our Ready. Has it been restarted since we last heard it?
void BridgeSignaling::hello(uint32_t epoch) {
  const bool restarted = peer_epoch_ != 0 && epoch != peer_epoch_;
  peer_epoch_ = epoch;
  if (!restarted || sessions_.empty()) return;
  // It no longer knows the viewers of these sessions: nobody would ever send
  // their Bye. End them here, so the streamer frees the slots now rather than
  // when ICE consent runs out.
  log("the signaling side was restarted: ending the " + std::to_string(sessions_.size()) + " session(s) it left behind");
  std::set<SessionId> orphans;
  orphans.swap(sessions_);
  for (SessionId s : orphans) {
    Message bye;
    bye.type = MessageType::Bye;
    bye.session = s;
    bye.reason = EndReason::Unknown;
    if (on_message) on_message(bye);
  }
}

void BridgeSignaling::send(const Message& m) {
  track(sessions_, m, kMaxTracked);
  // No holding here: with the link down, nobody can reach the viewer anyway.
  if (!link_.send(encode(m))) log(std::string(type_name(m.type)) + " not sent: link down");
}

// ---------------------------------------------------------------- with the signaling part

BridgeStreamer::BridgeStreamer(link::Link& link) : link_(link), epoch_(new_epoch()) {
  link_.on_frame = [this](const Bytes& frame) {
    std::string error;
    auto m = decode(frame, &error);
    if (!m) return log("frame from the streamer ignored: " + error);
    if (m->type == MessageType::Ready) return became_ready(*m);  // for us, not for the viewer
    track(sessions_, *m, kMaxTracked);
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

bool BridgeStreamer::forward(const Message& m) {
  if (!link_.send(encode(m))) return false;
  track(sessions_, m, kMaxTracked);
  return true;
}

size_t BridgeStreamer::held(SessionId s) const {
  size_t n = 0;
  for (const Message& m : held_) n += m.session == s;
  return n;
}

void BridgeStreamer::drop_held(SessionId s) {
  std::vector<Message> keep;
  for (Message& m : held_)
    if (m.session != s) keep.push_back(std::move(m));
  held_.swap(keep);
}

bool BridgeStreamer::held_starts_session(SessionId s) const {
  for (const Message& m : held_)
    if (m.session == s) return m.type == MessageType::Offer || m.type == MessageType::RequestOffer;
  return false;
}

void BridgeStreamer::became_ready(const Message& ready) {
  // Step 38: the same streamer as before (only the link bounced), or a new run of it?
  const bool restarted = streamer_epoch_ != 0 && ready.epoch != streamer_epoch_;
  streamer_epoch_ = ready.epoch;
  max_sessions_ = ready.max_sessions;
  ready_ = true;

  // Our answer first, so the streaming side can tell whether WE restarted.
  Message hello;
  hello.type = MessageType::Hello;
  hello.epoch = epoch_;
  link_.send(encode(hello));

  if (restarted && !sessions_.empty()) {
    // Its sessions died with it. Their viewers wait for nothing now: tell them.
    // What we held for them (candidates, a bye) has nobody to go to; a held
    // NEW session (an offer) is fine, the new streamer will take it.
    log("the streamer was restarted: its " + std::to_string(sessions_.size()) + " session(s) are gone");
    std::set<SessionId> gone;
    gone.swap(sessions_);
    for (SessionId s : gone) {
      if (!held_starts_session(s)) drop_held(s);
      Message bye;
      bye.type = MessageType::Bye;
      bye.session = s;
      bye.reason = EndReason::Failed;
      if (on_message) on_message(bye);
    }
  }

  log("the streamer is ready" + (held_.empty() ? std::string() : "; passing on " + std::to_string(held_.size()) + " held message(s)"));
  // Order matters: the ICE servers must be there before the offer that uses them.
  if (have_ice_servers_) link_.send(encode(ice_servers_));
  std::vector<Message> held = std::move(held_);
  held_.clear();
  for (const Message& m : held) forward(m);
  if (on_ready) on_ready(true);
}

void BridgeStreamer::handle(const Message& m) {
  if (ready_ && forward(m)) return;

  // Not ready. What is worth keeping?
  const SessionId s = m.session;
  const size_t mine = held(s);
  const bool live = sessions_.count(s) != 0;  // the streamer has this session already
  switch (m.type) {
    case MessageType::Bye:
      if (mine && held_starts_session(s)) {
        // The viewer gave up before the streamer woke: nothing to start.
        log("bye while holding session " + std::to_string(s) + ": its held messages are dropped");
        drop_held(s);
        return;
      }
      drop_held(s);  // candidates for a session that is ending: pointless
      if (live) {
        // A session the streamer runs: it must hear the end, or the viewer slot stays taken.
        held_.push_back(m);
        log("streamer not ready: holding the bye of session " + std::to_string(s));
      }
      return;
    case MessageType::Offer:
    case MessageType::RequestOffer: {
      drop_held(s);  // a new session attempt replaces an older held one OF THE SAME VIEWER
      size_t sessions = 0;
      std::set<SessionId> seen;
      for (const Message& h : held_)
        if (seen.insert(h.session).second) sessions++;
      if (sessions >= kMaxHeldSessions)
        return log(std::string(type_name(m.type)) + " of session " + std::to_string(s) + " dropped: too many sessions held");
      held_.push_back(m);
      log(std::string("streamer not ready: holding ") + type_name(m.type) + " of session " + std::to_string(s));
      if (on_need_streamer) on_need_streamer();
      return;
    }
    case MessageType::Answer:
    case MessageType::Candidate:
    case MessageType::EndOfCandidates:
      // Part of a session being held, or of one the streamer runs; anything
      // else belongs to no session.
      if (!mine && !live) return;
      if (mine >= kMaxHeldPerSession)
        return log(std::string(type_name(m.type)) + " of session " + std::to_string(s) + " dropped: too many held");
      held_.push_back(m);
      log(std::string("streamer not ready: holding ") + type_name(m.type) + " of session " + std::to_string(s));
      return;
    default:
      return;
  }
}

}  // namespace wr::pc
