// signaling — Step 17b: the SIGNALING part as a program of its own.
//
//   terminal 1:  ./build/signaling [port] [web root] [--link-port N] [--link-bind IP] [--call]
//                                  [--stun host:port]... [--no-stun] [--relay]
//   terminal 2:  ./build/streamer
//   browser:     http://localhost:8080/call.html?role=viewer
//
// This program serves the page and holds the WebSocket to the viewer. It has
// NO WebRTC in it: no SDP parser is called, no UDP socket is opened — and the
// build holds it to that: this program links wr_signaling (web + link protocol),
// not the stack (wr). No DTLS, ICE, SRTP or Mbed TLS ends up in the binary. Every
// message from the viewer is passed, as bytes, over a TCP link to the
// streamer program, and back:
//
//   web page <~ WebSocket ~> WsSignaling <-> BridgeStreamer <== TCP link ==> (streamer program)
//
// It is the part that stays on all the time. Start it alone and call from the
// page: the offer is HELD until a streamer connects and says "ready" — on a
// two-chip camera this is the moment the big chip is woken up.
//
// The link is plain TCP, unencrypted, and it carries the ICE passwords. So by
// default it only accepts a streamer on this machine (127.0.0.1). For a
// streamer on another machine (the ESP32-P4 on the same LAN), pass
// --link-bind 0.0.0.0 — on a network you trust, for tests.
//
// The ICE servers are configured HERE and sent to the streamer: in a product
// they arrive from the outside (cloud service, Matter command), through signaling.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/loop.h"
#include "harness/ws_signaling.h"
#include "http/http.h"
#include "link/tcp_link.h"
#include "pc/bridge.h"
#include "pc/parts.h"

using namespace wr;

int main(int argc, char** argv) {
  uint16_t port = 8080, link_port = 9000;
  std::string root = "web";
  std::string link_bind = "127.0.0.1";
  bool call_on_connect = false;
  std::vector<ice::StunServer> stun = {{"stun.l.google.com", 19302}};
  ice::TransportPolicy policy = ice::TransportPolicy::All;
  bool stun_given = false;
  int positional = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--call") == 0) call_on_connect = true;
    else if (std::strcmp(argv[i], "--no-stun") == 0) stun.clear();
    else if (std::strcmp(argv[i], "--relay") == 0) policy = ice::TransportPolicy::Relay;
    else if (std::strcmp(argv[i], "--link-bind") == 0 && i + 1 < argc) link_bind = argv[++i];
    else if (std::strcmp(argv[i], "--link-port") == 0 && i + 1 < argc) link_port = uint16_t(std::atoi(argv[++i]));
    else if (std::strcmp(argv[i], "--stun") == 0 && i + 1 < argc) {
      if (!stun_given) stun.clear();
      stun_given = true;
      std::string hp = argv[++i];
      size_t colon = hp.rfind(':');
      if (colon == std::string::npos) stun.push_back({hp, 3478});
      else stun.push_back({hp.substr(0, colon), uint16_t(std::atoi(hp.c_str() + colon + 1))});
    } else if (positional++ == 0) port = uint16_t(std::atoi(argv[i]));
    else root = argv[i];
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  EventLoop loop;

  // ---- the link to the streamer program: we wait for it ------------------------------------
  link::TcpLink link(loop);
  if (!link.listen(link_port, link_bind)) return 1;

  // ---- the stand-in for the streamer -----------------------------------------------------------
  pc::BridgeStreamer streamer(link);
  streamer.set_ice_servers(stun, policy);
  streamer.on_log = [](const std::string& s) { std::printf("   bridge: %s\n", s.c_str()); };
  streamer.on_need_streamer = [] {
    std::printf("!! a viewer is calling and no streamer is ready: start ./build/streamer\n"
                "   (on a two-chip camera this is where the signaling chip wakes the camera chip)\n");
  };

  // ---- the real signaling part: the web page over WebSocket ------------------------------------
  harness::WsSignaling signaling(loop, [&](const std::string& path) { return http::file_response(root, path); });
  signaling.on_log = [](const std::string& s) { std::printf("signaling: %s\n", s.c_str()); };

  // Same wiring as in the "together" program. We print sizes only: this
  // program is a courier and never looks inside.
  auto tap = [](bool to_streamer, const pc::Message& m) {
    const char* arrow = to_streamer ? "viewer -> streamer" : "streamer -> viewer";
    if (m.type == pc::MessageType::Offer || m.type == pc::MessageType::Answer)
      std::printf("#%u %s  %s (%zu bytes of SDP, not read here)\n", unsigned(m.session), arrow, pc::type_name(m.type), m.sdp.size());
    else if (m.type == pc::MessageType::Bye)
      std::printf("#%u %s  bye (%s)\n", unsigned(m.session), arrow, pc::reason_name(m.reason));
    else
      std::printf("#%u %s  %s\n", unsigned(m.session), arrow, pc::type_name(m.type));
  };
  pc::connect(signaling, streamer, tap);

  signaling.on_viewer_joined = [&](pc::SessionId id) {
    std::printf("#%u viewer connected (%zu page(s) open)\n", unsigned(id), signaling.viewers());
    if (!call_on_connect) return;
    // Flow 3 in split form: we cannot call into the streamer, but we can ASK it.
    pc::Message req;
    req.type = pc::MessageType::RequestOffer;
    req.session = id;
    tap(true, req);
    streamer.handle(req);
  };
  signaling.on_viewer_left = [&](pc::SessionId id) {
    std::printf("#%u viewer left (%zu page(s) open)\n", unsigned(id), signaling.viewers());
  };

  if (!signaling.listen(port)) return 1;
  std::printf("signaling part: page on http://localhost:%u/call.html?role=viewer\n"
              "                waiting for a streamer on TCP %s:%u\n", port, link_bind.c_str(), link_port);
  loop.run();
  return 0;
}
