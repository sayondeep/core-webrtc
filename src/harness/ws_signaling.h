// harness/ws_signaling.h — the TEST signaling part: a web page talks to us over WebSocket.
//
// This is one implementation of pc::Signaling (pc/parts.h). A product would
// use another one — Matter commands, a cloud service — and nothing else in the
// stack would change. Used on the desktop and, until the Matter adapter
// exists, on the ESP32-P4.
//
// What it does:
//   - serves web/call.html over HTTP
//   - accepts viewers on ws://<host>/ws, up to max_viewers at once (Step 38;
//     before: one); one more gets {"type":"full"} and is closed
//   - turns the page's JSON messages into pc::Message and back:
//
//       {"type":"offer","sdp":"v=0..."}                      Offer
//       {"type":"answer","sdp":"v=0..."}                     Answer
//       {"type":"candidate","candidate":{"candidate":"candidate:...",
//            "sdpMid":"0","sdpMLineIndex":0,"usernameFragment":"abcd"}}   Candidate
//       {"type":"candidate","candidate":null}                EndOfCandidates
//       {"type":"request-offer"}                             RequestOffer
//       {"type":"bye"}                                       Bye
//       {"type":"bye","reason":"out-of-resources"}           Bye from the camera, with why
//       {"type":"welcome","peers":1,"session":4711}          (ours, on connect)
//
//     (the same objects a browser's RTCSessionDescription / RTCIceCandidate
//      serialize to, so the page needs no conversion)
//   - a viewer that disappears without "bye" (closed tab, lost Wi-Fi) is
//     reported to the streamer as Bye
//
// Step 38 — SESSIONS. The harness names them (pc::SessionId, pc/messages.h):
//   - each connection has one current session id; the page never sends ids,
//     the harness stamps them, so a tab cannot reach another tab's session
//   - ids name a CALL ATTEMPT: a new offer / request-offer on a connection
//     whose session is still running ends that one (Bye, reason Replaced) and
//     takes a fresh id; so does a bye, in either direction. A late message
//     for an old id finds no connection: dropped (and the streamer is told
//     Bye, unless it was a Bye itself)
//   - ids come from a counter that only goes up, from a random start,
//     skipping 0 and ids in use. Not socket numbers: those are reused at once
//
// It never looks inside the SDP or a candidate: signaling is a courier.

#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>

#include "core/loop.h"
#include "http/http.h"
#include "pc/parts.h"
#include "ws/server.h"

namespace wr::harness {

// JSON <-> Message. from_json returns nullopt for anything that is not one of
// the messages above (untrusted input: it comes from a browser).
std::string to_json(const pc::Message& m);
std::optional<pc::Message> from_json(const std::string& text, std::string* error = nullptr);

class WsSignaling : public pc::Signaling {
 public:
  // serve: answers GET requests (the desktop reads ./web, the P4 serves from flash).
  WsSignaling(EventLoop& loop, std::function<http::Response(const std::string& path)> serve);

  bool listen(uint16_t port);

  void send(const pc::Message& m) override;

  // Step 38: how many pages may be connected at once (default 8). The
  // STREAMER decides how many sessions it serves (it answers the rest with a
  // Bye, reason out-of-resources); this only bounds sockets and memory here.
  void set_max_viewers(size_t n) { max_viewers_ = n; }

  // A page connected (with the id of its first session: a call can start) / left.
  std::function<void(pc::SessionId)> on_viewer_joined;
  std::function<void(pc::SessionId)> on_viewer_left;
  std::function<void(const std::string&)> on_log;

  bool has_viewer() const { return !viewers_.empty(); }
  size_t viewers() const { return viewers_.size(); }

 private:
  struct Viewer {
    pc::SessionId session = 0;  // its current call attempt
    bool live = false;          // a message about it has crossed: the streamer may have it
  };
  WebServer::Handlers handlers();
  pc::SessionId new_session_id();
  void renumber(WebServer::ClientId id);  // the connection's next call attempt gets a fresh id
  void to_streamer(const pc::Message& m) {
    if (on_message) on_message(m);
  }
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  std::function<http::Response(const std::string&)> serve_;
  WebServer server_;
  size_t max_viewers_ = 8;
  std::map<WebServer::ClientId, Viewer> viewers_;
  std::map<pc::SessionId, WebServer::ClientId> by_session_;
  pc::SessionId next_id_ = 0;  // random start, set in the constructor
};

}  // namespace wr::harness
