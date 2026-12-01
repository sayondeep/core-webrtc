// harness/ws_signaling.h — the TEST signaling part: a web page talks to us over WebSocket.
//
// This is one implementation of pc::Signaling (pc/parts.h). A product would
// use another one — Matter commands, a cloud service — and nothing else in the
// stack would change. Used on the desktop and, until the Matter adapter
// exists, on the ESP32-P4.
//
// What it does:
//   - serves web/call.html over HTTP
//   - accepts ONE viewer on ws://<host>/ws
//   - turns the page's JSON messages into pc::Message and back:
//
//       {"type":"offer","sdp":"v=0..."}                      Offer
//       {"type":"answer","sdp":"v=0..."}                     Answer
//       {"type":"candidate","candidate":{"candidate":"candidate:...",
//            "sdpMid":"0","sdpMLineIndex":0,"usernameFragment":"abcd"}}   Candidate
//       {"type":"candidate","candidate":null}                EndOfCandidates
//       {"type":"request-offer"}                             RequestOffer
//       {"type":"bye"}                                       Bye
//
//     (the same objects a browser's RTCSessionDescription / RTCIceCandidate
//      serialize to, so the page needs no conversion)
//   - a viewer that disappears without "bye" (closed tab, lost Wi-Fi) is
//     reported to the streamer as Bye
//
// It never looks inside the SDP or a candidate: signaling is a courier.

#pragma once

#include <functional>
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

  std::function<void()> on_viewer_joined;  // a page connected: a call can start
  std::function<void()> on_viewer_left;
  std::function<void(const std::string&)> on_log;

  bool has_viewer() const { return viewer_ != -1; }

 private:
  WebServer::Handlers handlers();
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  std::function<http::Response(const std::string&)> serve_;
  WebServer server_;
  WebServer::ClientId viewer_ = -1;
  bool said_bye_ = false;  // the viewer ended its session itself: no second bye when it disconnects
};

}  // namespace wr::harness
