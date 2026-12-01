#include "harness/ws_signaling.h"

#include "core/json.h"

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
    case MessageType::Bye: return "{\"type\":\"bye\"}";
    case MessageType::IceServers:
    case MessageType::Ready: break;  // internal to the device: never shown to the viewer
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
  } else {
    return no("unknown message type");
  }
  return m;
}

// The callbacks only capture `this`; they run later, from the event loop, when
// every member exists.
WebServer::Handlers WsSignaling::handlers() {
  WebServer::Handlers h;
  h.on_http = [this](const http::Request& req, const SocketAddr&) {
    if (req.method != "GET") return http::text_response(405, "Method Not Allowed", "only GET here\n");
    return serve_(req.path());
  };
  h.accept_ws = [](const http::Request& req) { return req.path() == "/ws"; };
  h.on_ws_open = [this](WebServer::ClientId id, const http::Request&) {
    if (viewer_ != -1) {  // one viewer at a time for now
      server_.ws_send(id, "{\"type\":\"full\"}");
      return server_.ws_close(id, ws::kCloseNormal, "busy");
    }
    viewer_ = id;
    said_bye_ = false;
    // The message the relay of Step 12 sent: "there is a peer in this room" — us.
    server_.ws_send(id, "{\"type\":\"welcome\",\"peers\":1}");
    if (on_viewer_joined) on_viewer_joined();
  };
  h.on_ws_close = [this](WebServer::ClientId id) {
    if (id != viewer_) return;
    viewer_ = -1;
    if (on_viewer_left) on_viewer_left();
    // Gone without a word (closed tab, lost Wi-Fi)? The streamer must hear it too.
    if (said_bye_) return;
    Message bye;
    bye.type = MessageType::Bye;
    if (on_message) on_message(bye);
  };
  h.on_ws_message = [this](WebServer::ClientId id, bool is_text, const std::string& text) {
    if (id != viewer_ || !is_text) return;
    std::string error;
    auto m = from_json(text, &error);
    if (!m) return log("message from the viewer ignored: " + error);
    said_bye_ = m->type == MessageType::Bye;  // a later offer starts a new session
    if (on_message) on_message(*m);
  };
  return h;
}

WsSignaling::WsSignaling(EventLoop& loop, std::function<http::Response(const std::string&)> serve)
    : serve_(std::move(serve)), server_(loop, handlers()) {}

bool WsSignaling::listen(uint16_t port) { return server_.listen(port); }

void WsSignaling::send(const Message& m) {
  if (viewer_ == -1) return log(std::string("no viewer: ") + pc::type_name(m.type) + " dropped");
  if (m.type == MessageType::IceServers || m.type == MessageType::Ready) return;  // not for the viewer
  server_.ws_send(viewer_, to_json(m));
}

}  // namespace wr::harness
