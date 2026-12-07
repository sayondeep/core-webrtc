#include "harness/ws_signaling.h"

#include "core/json.h"
#include "platform/platform.h"

namespace wr::harness {

using pc::Message;
using pc::MessageType;

std::string to_json(const Message& m) {
  switch (m.type) {
    case MessageType::Offer: return "{\"type\":\"offer\",\"sdp\":" + json::quote(m.sdp) + "}";
    case MessageType::Answer: return "{\"type\":\"answer\",\"sdp\":" + json::quote(m.sdp) + "}";
    case MessageType::Candidate:
      return "{\"type\":\"candidate\",\"candidate\":{\"candidate\":" + json::quote(m.candidate.candidate) +
             ",\"sdpMid\":" + json::quote(m.candidate.sdp_mid) +
             ",\"sdpMLineIndex\":" + std::to_string(m.candidate.sdp_mline_index) +
             ",\"usernameFragment\":" + json::quote(m.candidate.username_fragment) + "}}";
    case MessageType::EndOfCandidates: return "{\"type\":\"candidate\",\"candidate\":null}";
    case MessageType::RequestOffer: return "{\"type\":\"request-offer\"}";
    case MessageType::Bye:
      if (m.reason == pc::EndReason::Unknown) return "{\"type\":\"bye\"}";
      return std::string("{\"type\":\"bye\",\"reason\":\"") + pc::reason_name(m.reason) + "\"}";
    case MessageType::IceServers:
    case MessageType::Ready:
    case MessageType::Hello: break;  // internal to the device: never shown to the viewer
  }
  return "{}";
}

std::optional<Message> from_json(const std::string& text, std::string* error) {
  auto no = [&](const char* why) -> std::optional<Message> {
    if (error) *error = why;
    return std::nullopt;
  };
  auto v = json::parse(text);
  if (!v || !v->is_object()) return no("not a JSON object");
  std::string type = v->str("type");
  Message m;
  if (type == "offer" || type == "answer") {
    m.type = type == "offer" ? MessageType::Offer : MessageType::Answer;
    m.sdp = v->str("sdp");
    if (m.sdp.empty()) return no("no sdp");
  } else if (type == "candidate") {
    const json::Value* c = v->get("candidate");
    if (!c || c->is_null()) {
      m.type = MessageType::EndOfCandidates;
    } else if (c->is_object()) {
      m.type = MessageType::Candidate;
      m.candidate.candidate = c->str("candidate");
      m.candidate.sdp_mid = c->str("sdpMid");
      m.candidate.username_fragment = c->str("usernameFragment");
      if (const json::Value* i = c->get("sdpMLineIndex")) m.candidate.sdp_mline_index = int(i->number);
      // Browsers signal the end of candidates also as an empty candidate string.
      if (m.candidate.candidate.empty()) m.type = MessageType::EndOfCandidates;
    } else {
      return no("candidate is not an object");
    }
  } else if (type == "request-offer") {
    m.type = MessageType::RequestOffer;
  } else if (type == "bye") {
    m.type = MessageType::Bye;
    m.reason = pc::EndReason::Hangup;  // a page that says bye hangs up on purpose
  } else {
    return no("unknown message type");
  }
  return m;
}

pc::SessionId WsSignaling::new_session_id() {
  // Up from a random start: an id is not used again soon, so a late message
  // for an ended attempt (or for the sessions of an earlier run of this
  // program, still alive in a split streamer) is unlikely to hit a new one.
  for (int tries = 0; tries < 65536; tries++) {
    pc::SessionId id = ++next_id_;
    if (id != 0 && !by_session_.count(id)) return id;
  }
  return 0;  // 65535 connections at once: not on this harness
}

void WsSignaling::renumber(WebServer::ClientId id) {
  auto it = viewers_.find(id);
  if (it == viewers_.end()) return;
  by_session_.erase(it->second.session);
  it->second.session = new_session_id();
  it->second.live = false;
  by_session_[it->second.session] = id;
}

// The callbacks only capture `this`; they run later, from the event loop, when
// every member exists.
//
// RE-ENTRANCY. Two calls here can run other callbacks before they return:
//   server_.ws_send   a failed send drops the connection AT ONCE: on_ws_close
//                     runs inside it
//   to_streamer       the streamer may answer right away: send() runs inside it
// So after either one, look the viewer up again; never keep a reference.
WebServer::Handlers WsSignaling::handlers() {
  WebServer::Handlers h;
  h.on_http = [this](const http::Request& req, const SocketAddr&) {
    if (req.method != "GET") return http::text_response(405, "Method Not Allowed", "only GET here\n");
    return serve_(req.path());
  };
  h.accept_ws = [](const http::Request& req) { return req.path() == "/ws"; };
  h.on_ws_open = [this](WebServer::ClientId id, const http::Request&) {
    if (viewers_.size() >= max_viewers_) {
      log("viewer refused: " + std::to_string(viewers_.size()) + " connected already");
      server_.ws_send(id, "{\"type\":\"full\"}");
      return server_.ws_close(id, ws::kCloseNormal, "busy");
    }
    pc::SessionId session = new_session_id();
    viewers_[id] = Viewer{session, false};
    by_session_[session] = id;
    // The message the relay of Step 12 sent: "there is a peer in this room" —
    // us. Step 38: and the number of this page's first session.
    if (!server_.ws_send(id, "{\"type\":\"welcome\",\"peers\":1,\"session\":" + std::to_string(session) + "}")) return;
    if (on_viewer_joined) on_viewer_joined(session);
  };
  h.on_ws_close = [this](WebServer::ClientId id) {
    auto it = viewers_.find(id);
    if (it == viewers_.end()) return;
    Viewer v = it->second;
    by_session_.erase(v.session);
    viewers_.erase(it);  // first: whatever runs below finds this page gone
    if (on_viewer_left) on_viewer_left(v.session);
    // Gone without a word (closed tab, lost Wi-Fi)? The streamer must hear it too.
    if (!v.live) return;
    Message bye;
    bye.type = MessageType::Bye;
    bye.session = v.session;
    bye.reason = pc::EndReason::Unknown;
    to_streamer(bye);
  };
  h.on_ws_message = [this](WebServer::ClientId id, bool is_text, const std::string& text) {
    auto it = viewers_.find(id);
    if (it == viewers_.end() || !is_text) return;
    std::string error;
    auto m = from_json(text, &error);
    if (!m) return log("message from the viewer ignored: " + error);
    switch (m->type) {
      case MessageType::Offer:
      case MessageType::RequestOffer:
        if (it->second.live) {
          // A new call attempt while the last one still runs: end that one.
          Message bye;
          bye.type = MessageType::Bye;
          bye.session = it->second.session;
          bye.reason = pc::EndReason::Replaced;
          renumber(id);
          to_streamer(bye);
          it = viewers_.find(id);
          if (it == viewers_.end()) return;
        }
        break;
      case MessageType::Bye:
        if (!it->second.live) return;  // nothing to end
        m->session = it->second.session;
        renumber(id);  // the next attempt is a new session
        return to_streamer(*m);
      default:
        break;
    }
    it->second.live = true;
    m->session = it->second.session;  // stamped here: the page never chooses
    to_streamer(*m);
  };
  return h;
}

WsSignaling::WsSignaling(EventLoop& loop, std::function<http::Response(const std::string&)> serve)
    : serve_(std::move(serve)), server_(loop, handlers()) {
  platform::fill_random(reinterpret_cast<uint8_t*>(&next_id_), sizeof next_id_);
}

bool WsSignaling::listen(uint16_t port) { return server_.listen(port); }

void WsSignaling::send(const Message& m) {
  if (m.type == MessageType::IceServers || m.type == MessageType::Ready || m.type == MessageType::Hello) return;  // not for a viewer
  auto s = by_session_.find(m.session);
  if (s == by_session_.end()) {
    // The page left, or moved on to a new attempt. Nobody to tell; but the
    // streamer must not keep a session nobody will ever end.
    log(std::string("no viewer for session ") + std::to_string(m.session) + ": " + pc::type_name(m.type) + " dropped");
    if (m.type == MessageType::Bye) return;
    Message bye;
    bye.type = MessageType::Bye;
    bye.session = m.session;
    bye.reason = pc::EndReason::Unknown;
    return to_streamer(bye);
  }
  WebServer::ClientId id = s->second;
  if (m.type == MessageType::Bye) renumber(id);  // the camera ended it: the next attempt is new
  else viewers_[id].live = true;
  server_.ws_send(id, to_json(m));  // may drop the page (and run on_ws_close): nothing after this
}

}  // namespace wr::harness
