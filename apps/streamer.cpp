// streamer — Step 17b: the STREAMING part as a program of its own.
//
//   terminal 1:  ./build/signaling
//   terminal 2:  ./build/streamer [--link host:port]        (default 127.0.0.1:9000)
//   ESP32-P4:    esp32/streamer (same code; the signaling program stays on the Mac,
//                started with --link-bind 0.0.0.0, and the link crosses the Wi-Fi)
//
// All the WebRTC work, and nothing else: no web server, no WebSocket, no JSON.
// Offers and candidates reach it as bytes over a TCP link from the signaling
// program; its answers and candidates go back the same way. Media (so far:
// the ICE checks) flows over UDP DIRECTLY between this program and the browser.
//
//   (signaling program) <== TCP link ==> BridgeSignaling <-> LocalStreamer -- UDP --> browser
//
// It reaches out to the signaling program, retries until that is running,
// and announces "ready" each time the link comes up. Stop and restart either
// program: the other one carries on.
//
// This is the part that could sleep. On an ESP32-P4 + C6 camera the same
// LocalStreamer runs on the P4, and only the link changes (SDIO for TCP).

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/loop.h"
#include "link/tcp_link.h"
#include "pc/bridge.h"
#include "pc/local_streamer.h"
#include "pc/parts.h"

using namespace wr;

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

int streamer_main(int argc, char** argv) {
  std::string host = "127.0.0.1";
  uint16_t port = 9000;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--link") == 0 && i + 1 < argc) {
      std::string hp = argv[++i];
      size_t colon = hp.rfind(':');
      host = hp.substr(0, colon);
      if (colon != std::string::npos) port = uint16_t(std::atoi(hp.c_str() + colon + 1));
    }
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  auto target = SocketAddr::resolve(host, port);
  if (!target) return 1;

  EventLoop loop;
  link::TcpLink link(loop);

  // ---- the stand-in for the signaling part -----------------------------------------------------
  pc::BridgeSignaling signaling(link);
  signaling.on_log = [](const std::string& s) { std::printf("   bridge: %s\n", s.c_str()); };

  // ---- the real streaming part ---------------------------------------------------------------------
  // What this device is. Its ICE servers are NOT set here: they arrive from the
  // signaling side in an ice-servers message.
  pc::Configuration config;
  config.media.push_back(pc::camera_video_capability());
  pc::LocalStreamer streamer(loop, config);
  signaling.set_max_sessions(uint8_t(streamer.max_sessions()));  // told to the signaling side in Ready
  streamer.on_log = [](const std::string& s) { std::printf("   %s\n", s.c_str()); };
  // Step 38: every line about a session says which one ("#4711").
  streamer.on_ice_connection_state = [&](pc::SessionId id, ice::State s) {
    const pc::LocalStreamer::Session* session = streamer.session(id);
    const ice::Agent* agent = session && session->peer_connection() ? session->peer_connection()->ice_agent() : nullptr;
    if (s == ice::State::Connected && agent && agent->selected()) {
      std::printf("#%u ICE CONNECTED: selected pair %s, we are %s\n", unsigned(id), agent->describe(*agent->selected()).c_str(),
                  ice::role_name(agent->role()));
    } else if (s == ice::State::Failed) {
      std::printf("#%u ICE FAILED: no working pair, or consent expired (the viewer is gone) -> stop sending\n", unsigned(id));
    }
  };
  // Step 20: "connected" = ICE has a path AND the DTLS handshake is done.
  streamer.on_connection_state = [&](pc::SessionId id, pc::ConnectionState s) {
    const pc::LocalStreamer::Session* session = streamer.session(id);
    const pc::PeerConnection* pc = session ? session->peer_connection() : nullptr;
    const dtls::Transport* d = pc ? pc->dtls() : nullptr;
    if (s == pc::ConnectionState::Connected && d)
      std::printf("#%u DTLS CONNECTED (%s, %s): %s, %s, SRTP profile 0x%04x, handshake %lld ms\n", unsigned(id), dtls::role_name(d->role()),
                  d->role() == dtls::Role::Client ? "we sent the ClientHello" : "the viewer sent the ClientHello",
                  d->result().version.c_str(), d->result().cipher_suite.c_str(), unsigned(d->result().srtp_profile),
                  static_cast<long long>(d->result().handshake_ms));
    else if (s == pc::ConnectionState::Failed)
      std::printf("#%u CONNECTION FAILED%s%s\n", unsigned(id), d && !d->error().empty() ? ": " : "", d ? d->error().c_str() : "");
  };
  streamer.on_session_ended = [&](pc::SessionId id, pc::EndReason why) {
    std::printf("#%u SESSION ENDED (%s): %zu viewer(s) left\n", unsigned(id), pc::reason_name(why), streamer.session_count());
  };

  pc::connect(signaling, streamer, [](bool to_streamer, const pc::Message& m) {
    const char* arrow = to_streamer ? "<-" : "->";  // as seen from the camera
    switch (m.type) {
      case pc::MessageType::Offer:
      case pc::MessageType::Answer:
        std::printf("\n#%u %s %s\n", unsigned(m.session), arrow, pc::type_name(m.type));
        print_sdp(to_streamer ? "their SDP" : "our SDP", m.sdp);
        break;
      case pc::MessageType::Candidate:
        std::printf("#%u %s candidate %s\n", unsigned(m.session), arrow, m.candidate.candidate.c_str());
        break;
      case pc::MessageType::Bye:
        std::printf("#%u %s bye (%s)\n", unsigned(m.session), arrow, pc::reason_name(m.reason));
        break;
      default:
        std::printf("#%u %s %s\n", unsigned(m.session), arrow, pc::type_name(m.type));
    }
  });

  std::printf("streaming part: connecting to the signaling program at %s ...\n", target->to_string().c_str());
  link.connect(*target);
  loop.run();
  return 0;
}

#ifndef ESP_PLATFORM
int main(int argc, char** argv) { return streamer_main(argc, argv); }
#endif
