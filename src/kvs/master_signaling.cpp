// master_signaling.cpp — the signaling part of a KVS master (Step R5a). See master_signaling.h.

#include "kvs/master_signaling.h"

namespace wr::kvs {

namespace {
std::string tag(pc::SessionId id) { return "#" + std::to_string(id); }
}  // namespace

pc::SessionId MasterSignaling::allocate() {
  // The next free number, never 0, never one still in use (65535 call attempts
  // later the counter wraps; a session that old may still be live).
  for (;;) {
    const pc::SessionId id = next_++;
    if (next_ == 0) next_ = 1;
    if (id != 0 && viewer_of_.find(id) == viewer_of_.end()) return id;
  }
}

void MasterSignaling::forget(pc::SessionId id) {
  auto it = viewer_of_.find(id);
  if (it == viewer_of_.end()) return;
  auto current = session_of_.find(it->second);
  if (current != session_of_.end() && current->second == id) session_of_.erase(current);
  viewer_of_.erase(it);
}

std::string MasterSignaling::viewer_of(pc::SessionId id) const {
  auto it = viewer_of_.find(id);
  return it == viewer_of_.end() ? "" : it->second;
}

void MasterSignaling::handle(const Incoming& m) {
  using Type = Incoming::Type;
  if (m.type == Type::offer) {
    if (m.sender.empty()) return log("an offer without a senderClientId: ignored");
    // The same viewer again: a new attempt. The old one ends first, so the
    // streamer frees its slot (a camera serves only a few viewers at once).
    auto old = session_of_.find(m.sender);
    if (old != session_of_.end()) {
      const pc::SessionId old_id = old->second;
      log(tag(old_id) + " replaced: viewer " + m.sender + " offers again");
      forget(old_id);
      pc::Message bye;
      bye.type = pc::MessageType::Bye;
      bye.session = old_id;
      bye.reason = pc::EndReason::Replaced;
      if (on_message) on_message(bye);
    }
    const pc::SessionId id = allocate();
    viewer_of_[id] = m.sender;
    session_of_[m.sender] = id;
    log(tag(id) + " is viewer " + m.sender);
    pc::Message offer;
    offer.type = pc::MessageType::Offer;
    offer.session = id;
    offer.sdp = m.sdp;
    if (on_message) on_message(offer);
    return;
  }
  if (m.type == Type::candidate) {
    auto it = session_of_.find(m.sender);
    if (it == session_of_.end()) return log("a candidate from " + m.sender + " without a session: dropped");
    pc::Message c;
    c.session = it->second;
    if (m.candidate.empty()) {  // RTCPeerConnection's "no more candidates"
      c.type = pc::MessageType::EndOfCandidates;
    } else {
      c.type = pc::MessageType::Candidate;
      c.candidate.candidate = m.candidate;
      c.candidate.sdp_mid = m.sdp_mid;
      c.candidate.sdp_mline_index = m.sdp_mline_index < 0 ? 0 : m.sdp_mline_index;
    }
    if (on_message) on_message(c);
    return;
  }
  if (m.type == Type::answer) log("an answer from " + m.sender + ": a master never offers, ignored");
  // go_away, reconnect_ice_server, status, unknown: the caller's.
}

void MasterSignaling::send(const pc::Message& m) {
  if (m.type == pc::MessageType::Bye) {  // the streamer ended it: nothing to tell KVS
    forget(m.session);
    return;
  }
  const std::string viewer = viewer_of(m.session);
  if (viewer.empty()) return;  // a session that ended meanwhile
  std::string text;
  switch (m.type) {
    case pc::MessageType::Answer:
      text = outgoing("SDP_ANSWER", viewer, answer_payload(m.sdp), "answer-" + std::to_string(m.session));
      break;
    case pc::MessageType::Candidate:
      text = outgoing("ICE_CANDIDATE", viewer,
                      candidate_payload(m.candidate.candidate, m.candidate.sdp_mid, m.candidate.sdp_mline_index));
      break;
    case pc::MessageType::Offer:
      return log(tag(m.session) + " an offer from the streamer: a KVS master answers, it does not offer");
    default:
      return;  // EndOfCandidates: KVS viewers need no message for it
  }
  if (!send_text || !send_text(text)) {
    log(tag(m.session) + " " + pc::type_name(m.type) + " not sent: the channel is down");
  }
}

}  // namespace wr::kvs
