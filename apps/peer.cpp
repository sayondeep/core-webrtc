// peer — OUR C++ code takes the place of one browser: a camera a web page can call.
//
//   ./build/peer [port] [web root] [--call] [--stun host:port]... [--no-stun] [--relay]
//                                                  (port 8080, serves ./web,
//                                                   STUN stun.l.google.com:19302)
//   ESP32-P4: esp32/peer (same code, port 80, page served from flash)
//   open http://localhost:8080/call.html?role=viewer
//
//   button 1 "I send the offer"        -> we ANSWER Chrome's offer
//   button 2 "Ask the camera ..."      -> we write an OFFER, Chrome answers
//   --call                             -> we send an offer as soon as a viewer connects
//   --stun / --no-stun                 -> the ICE servers of this session (srflx candidates)
//   --relay                            -> transport policy "relay": no host/srflx at all
//
// Since Step 17a this file holds no WebRTC logic. It only WIRES two parts
// (pc/parts.h) inside one program — the "together" flavour:
//
//     web page  <~ WebSocket ~>  harness::WsSignaling  <- Message ->  pc::LocalStreamer
//                                (the signaling part)                 (the streaming part:
//                                                                      PeerConnection: SDP + ICE)
//
// Every message that crosses between the two is printed here (the "tap").
// In Step 17b the same two parts run as two programs, joined by a link.
//
// What works: offer/answer in both directions (Step 14), candidate gathering
// and trickle (15), connectivity checks (16), nomination + consent (17) ->
// the page shows iceConnectionState "connected" and "ICE pair ... nominated=true".
// What does not work yet, and what you will see because of it:
//   - Chrome starts DTLS on the selected pair ("first byte 22 = DTLS") and
//     nobody answers: connectionState stays "connecting", then "failed".
//     The DTLS fingerprint in our SDP is a random placeholder (certificate: A5)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/loop.h"
#include "harness/ws_signaling.h"
#include "http/http.h"
#include "pc/local_streamer.h"
#include "pc/parts.h"

using namespace wr;

// Print an SDP with a margin, so it stands out in the log.
static void print_sdp(const char* title, const std::string& text) {
  std::printf("---- %s (%zu bytes) ----\n", title, text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t eol = text.find("\r\n", pos);
    if (eol == std::string::npos) eol = text.size();
    std::printf("  | %s\n", text.substr(pos, eol - pos).c_str());
    pos = eol + 2;
  }
}

#ifdef ESP_PLATFORM
// The board has no web/ folder: esp32/peer/main/main.cpp serves the page from flash.
http::Response embedded_file(const std::string& path);
#endif

int peer_main(int argc, char** argv) {
  uint16_t port = 8080;
  std::string root = "web";
  bool call_on_connect = false;

  // What this device is, and the ICE servers and policy of its sessions. In a
  // browser this is the RTCPeerConnection configuration; on a Matter camera the
  // ICE servers arrive with each session (ICEServers, ICETransportPolicy).
  pc::Configuration config;
  config.media.push_back(pc::camera_video_capability());
  config.ice.stun_servers.push_back({"stun.l.google.com", 19302});
  bool stun_given = false;
  int positional = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--call") == 0) call_on_connect = true;
    else if (std::strcmp(argv[i], "--no-stun") == 0) config.ice.stun_servers.clear();
    else if (std::strcmp(argv[i], "--relay") == 0) config.ice.policy = ice::TransportPolicy::Relay;
    else if (std::strcmp(argv[i], "--stun") == 0 && i + 1 < argc) {
      if (!stun_given) config.ice.stun_servers.clear();  // the first --stun replaces the default
      stun_given = true;
      std::string hp = argv[++i];
      size_t colon = hp.rfind(':');
      if (colon == std::string::npos) config.ice.stun_servers.push_back({hp, 3478});
      else config.ice.stun_servers.push_back({hp.substr(0, colon), uint16_t(std::atoi(hp.c_str() + colon + 1))});
    } else if (positional++ == 0) port = uint16_t(std::atoi(argv[i]));
    else root = argv[i];
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  EventLoop loop;

  // ---- the signaling part: a web page over WebSocket ---------------------------------------
  harness::WsSignaling signaling(loop, [&](const std::string& path) {
#ifdef ESP_PLATFORM
    (void)root;
    return embedded_file(path);
#else
    return http::file_response(root, path);
#endif
  });
  signaling.on_log = [](const std::string& s) { std::printf("signaling: %s\n", s.c_str()); };

  // ---- the streaming part: PeerConnection (SDP + ICE; later DTLS, SRTP, media) -----------------
  pc::LocalStreamer streamer(loop, config);
  streamer.on_log = [](const std::string& s) { std::printf("   %s\n", s.c_str()); };
  streamer.on_ice_connection_state = [&](ice::State s) {
    if (s == ice::State::Connected) {
      const ice::Agent* agent = streamer.peer_connection()->ice_agent();
      std::printf("ICE CONNECTED: selected pair %s, we are %s\n", agent->describe(*agent->selected()).c_str(),
                  ice::role_name(agent->role()));
    } else if (s == ice::State::Failed) {
      std::printf("ICE FAILED: no working pair, or consent expired (the viewer is gone) -> stop sending\n");
    }
  };
  // Step 20: "connected" = ICE has a path AND the DTLS handshake is done.
  streamer.on_connection_state = [&](pc::ConnectionState s) {
    const pc::PeerConnection* pc = streamer.peer_connection();
    const dtls::Transport* d = pc ? pc->dtls() : nullptr;
    if (s == pc::ConnectionState::Connected && d)
      std::printf("DTLS CONNECTED (%s, %s): %s, %s, SRTP profile 0x%04x, handshake %lld ms\n", dtls::role_name(d->role()),
                  d->role() == dtls::Role::Client ? "we sent the ClientHello" : "the viewer sent the ClientHello",
                  d->result().version.c_str(), d->result().cipher_suite.c_str(), unsigned(d->result().srtp_profile),
                  static_cast<long long>(d->result().handshake_ms));
    else if (s == pc::ConnectionState::Failed)
      std::printf("CONNECTION FAILED%s%s\n", d && !d->error().empty() ? ": " : "", d ? d->error().c_str() : "");
  };

  // ---- together: wire them, and watch every message that crosses ---------------------------------
  pc::connect(signaling, streamer, [](bool to_streamer, const pc::Message& m) {
    const char* arrow = to_streamer ? "<-" : "->";  // as seen from the camera: <- received, -> sent
    switch (m.type) {
      case pc::MessageType::Offer:
      case pc::MessageType::Answer:
        std::printf("\n%s %s\n", arrow, pc::type_name(m.type));
        print_sdp(to_streamer ? "their SDP" : "our SDP", m.sdp);
        break;
      case pc::MessageType::Candidate:
        std::printf("%s candidate %s\n", arrow, m.candidate.candidate.c_str());
        break;
      default:
        std::printf("%s %s\n", arrow, pc::type_name(m.type));
    }
  });

  signaling.on_viewer_joined = [&] {
    std::printf("viewer connected\n");
    if (call_on_connect) streamer.call();  // flow 3: the camera starts the session
  };
  signaling.on_viewer_left = [] { std::printf("viewer left\n"); };

  if (!signaling.listen(port)) return 1;
  std::printf("peer (a camera) on http://localhost:%u/call.html?role=viewer\n", port);

  loop.run();
  return 0;
}

#ifndef ESP_PLATFORM
int main(int argc, char** argv) { return peer_main(argc, argv); }
#endif
