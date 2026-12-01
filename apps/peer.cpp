// peer — Step 14: OUR C++ code takes the place of one browser.
//          Step 15: it gathers ICE candidates and trickles them to the viewer.
//          Step 16: it answers the viewer's ICE checks and sends its own.
//          Step 17: one pair is nominated and kept alive by consent checks.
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
// In Step 12 two browser pages talked through a relay. Here the page talks to
// THIS program: it is the web server, the signaling end point and (step by
// step) the WebRTC peer — a camera that will send H.264 video.
//
// What works after this step:
//   - reads an "offer" (JSON -> SDP -> structs) and answers it
//   - writes an "offer" and checks the "answer" that comes back
//   - in both directions Chrome reaches signalingState "stable"
//   - Step 15: right after our offer/answer goes out, we gather candidates (host
//     per interface, srflx from STUN) and trickle each one; then a null
//     candidate = "end of candidates".
//   - Step 16: an ice::Agent per session. It answers Chrome's connectivity
//     checks (after verifying USERNAME and MESSAGE-INTEGRITY with our ice-pwd)
//     and sends its own, signed with Chrome's ice-pwd. Chrome's address is
//     learned from its first check (peer-reflexive): its candidate is an mDNS
//     name. Watch for "request ... answered" and "SUCCESS ...".
//   - Step 17: the controlling side (the offerer) nominates one pair with
//     USE-CANDIDATE; both sides then use it ("SELECTED ..."). A consent check
//     every ~5 s keeps it; 30 s without an answer ends the session.
//     ICE is complete: chrome://webrtc-internals shows the pair as nominated.
// What does not work yet, and what you will see because of it:
//   - Chrome starts DTLS on the selected pair ("first byte 22 = DTLS") and
//     nobody answers: connectionState stays "connecting", then "failed".
//     The DTLS fingerprint in our SDP is a random placeholder (certificate: A5)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/json.h"
#include "core/loop.h"
#include "ice/agent.h"
#include "ice/candidate.h"
#include "ice/credentials.h"
#include "ice/gatherer.h"
#include "platform/platform.h"
#include "sdp/negotiate.h"
#include "sdp/sdp.h"
#include "stun/message.h"
#include "ws/server.h"

using namespace wr;
using ClientId = WebServer::ClientId;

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

// What this peer is: a camera with one H.264 video stream.
// Fresh ICE credentials and stream ids every time: one call = one session.
static sdp::LocalParams make_local_params() {
  sdp::LocalParams local;

  // Fresh ICE credentials for this session (used from Step 16 on).
  ice::Credentials cred = ice::random_credentials();
  local.ice_ufrag = cred.ufrag;
  local.ice_pwd = cred.pwd;

  // PLACEHOLDER until the DTLS steps: 32 random bytes instead of the SHA-256 of
  // a real certificate. Chrome only compares it during the DTLS handshake.
  local.fingerprint.algorithm = "sha-256";
  local.fingerprint.digest.resize(32);
  platform::fill_random(local.fingerprint.digest.data(), 32);

  sdp::MediaCapability video;
  video.kind = "video";
  video.can_send = true;  // a camera: send only
  video.can_recv = false;

  // The one codec a Matter camera must have, in the flavour every browser
  // offers: Constrained Baseline (42e0), level 3.1 (1f), fragmentation allowed.
  sdp::Codec h264;
  h264.payload_type = 96;  // only used in our own offers; an answer reuses the offer's number
  h264.name = "H264";
  h264.clock_rate = 90000;
  h264.fmtp = "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f";
  // rtcp_fb stays empty: we add "nack pli", "nack", ... in the steps that implement them.
  video.codecs.push_back(h264);

  // Identity of the stream we will send: a random SSRC and a random CNAME.
  uint8_t r[12];
  platform::fill_random(r, sizeof r);
  video.ssrc = uint32_t(r[0]) << 24 | uint32_t(r[1]) << 16 | uint32_t(r[2]) << 8 | r[3];
  video.cname = to_hex(r + 4, 8);
  video.msid = "wr-stream wr-video";
  // Which stream this is and its limits (RFC 8851). Used in our offers.
  video.rids.push_back({"hi", true, "max-width=1920;max-height=1080;max-fps=30"});
  local.media.push_back(video);
  return local;
}

#ifdef ESP_PLATFORM
// The board has no web/ folder: esp32/peer/main/main.cpp serves the page from flash.
http::Response embedded_file(const std::string& path);
#endif

int peer_main(int argc, char** argv) {
  uint16_t port = 8080;
  std::string root = "web";
  bool call_on_connect = false;
  // The ICE servers and policy of a session. In the browser they are the
  // RTCPeerConnection configuration; on a Matter camera they arrive with the
  // session (ICEServers, ICETransportPolicy fields of the offer commands).
  ice::GatherConfig ice_config;
  ice_config.stun_servers.push_back({"stun.l.google.com", 19302});
  bool stun_given = false;
  int positional = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--call") == 0) call_on_connect = true;
    else if (std::strcmp(argv[i], "--no-stun") == 0) ice_config.stun_servers.clear();
    else if (std::strcmp(argv[i], "--relay") == 0) ice_config.policy = ice::TransportPolicy::Relay;
    else if (std::strcmp(argv[i], "--stun") == 0 && i + 1 < argc) {
      if (!stun_given) ice_config.stun_servers.clear();  // the first --stun replaces the default
      stun_given = true;
      std::string hp = argv[++i];
      size_t colon = hp.rfind(':');
      if (colon == std::string::npos) ice_config.stun_servers.push_back({hp, 3478});
      else ice_config.stun_servers.push_back({hp.substr(0, colon), uint16_t(std::atoi(hp.c_str() + colon + 1))});
    } else if (positional++ == 0) port = uint16_t(std::atoi(argv[i]));
    else root = argv[i];
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  EventLoop loop;
  WebServer* server = nullptr;
  ClientId viewer = -1;  // one viewer at a time for now

  // The offer we sent and are waiting to see answered (JSEP: "have-local-offer").
  std::optional<sdp::Session> pending_offer;

  // ---- Steps 15-16: one ICE agent per session ---------------------------------------------
  std::unique_ptr<ice::Agent> agent;

  // The ICE parameters of the other side, from its SDP. With BUNDLE they are
  // the same in every media section; take the first section that is in use.
  auto apply_remote_ice = [&](const sdp::Session& remote) {
    for (const sdp::Media& m : remote.media) {
      if (m.rejected() || m.ice_ufrag.empty()) continue;
      agent->set_remote_credentials(m.ice_ufrag, m.ice_pwd);
      std::printf("   ice: remote ufrag %s, checks can be sent now\n", m.ice_ufrag.c_str());
      return;
    }
  };

  // JSEP: setLocalDescription() starts gathering. We call this right after our
  // offer or answer went out, so every candidate travels BEHIND the SDP it
  // belongs to (the page applies messages strictly in order).
  //   local  = the SDP we just sent (its ufrag/pwd are what Chrome will use to reach us)
  //   role   = offerer: controlling, answerer: controlled (RFC 8445 §6.1.1)
  auto start_ice = [&](ClientId id, const sdp::Session& local, ice::Role role) {
    ice::Agent::Config cfg;
    cfg.role = role;
    cfg.gather = ice_config;
    // With BUNDLE every media section shares one transport, so every candidate
    // belongs to the first section: sdpMid of media[0], sdpMLineIndex 0.
    std::string mid = local.media.empty() ? "0" : local.media[0].mid;
    if (!local.media.empty()) cfg.local = {local.media[0].ice_ufrag, local.media[0].ice_pwd};
    std::string ufrag = cfg.local.ufrag;
    std::printf("\nICE starts: %zu STUN server(s), policy %s\n", ice_config.stun_servers.size(),
                ice_config.policy == ice::TransportPolicy::All ? "all" : "relay");

    agent = std::make_unique<ice::Agent>(loop, cfg);  // a new session = new sockets
    agent->on_log = [](const std::string& s) { std::printf("   ice: %s\n", s.c_str()); };
    agent->on_candidate = [&, id, mid, ufrag](const ice::Candidate& c) {
      // The same JSON a browser's RTCIceCandidate.toJSON() produces.
      std::string line = c.to_sdp();
      server->ws_send(id, "{\"type\":\"candidate\",\"candidate\":{\"candidate\":" + json::quote(line) +
                              ",\"sdpMid\":" + json::quote(mid) + ",\"sdpMLineIndex\":0,\"usernameFragment\":" +
                              json::quote(ufrag) + "}}");
      std::printf("-> candidate %s\n", line.c_str());
    };
    agent->on_gathering_done = [&, id] {
      server->ws_send(id, "{\"type\":\"candidate\",\"candidate\":null}");
      std::printf("-> candidate null  (end of candidates)\n");
    };
    // A pair works when BOTH directions were checked: their request answered by
    // us (Chrome's side "succeeded") and our request answered by them.
    agent->on_pair_succeeded = [&](const ice::Agent::Pair& p) {
      std::printf("ICE: pair %s works in both directions: %d request(s) from them answered, our check answered in %lld ms\n",
                  agent->describe(p).c_str(), p.requests_received, static_cast<long long>(p.rtt_ms));
    };
    // Step 17
    agent->on_selected = [&](const ice::Agent::Pair& p) {
      std::printf("ICE CONNECTED: selected pair %s, we are %s\n", agent->describe(p).c_str(),
                  ice::role_name(agent->role()));
    };
    agent->on_state = [&](ice::State st) {
      if (st == ice::State::Failed)
        std::printf("ICE FAILED: no working pair, or consent expired (the viewer is gone) -> stop sending\n");
    };
    agent->start();
  };

  auto send_offer = [&](ClientId id) {
    sdp::Session offer = sdp::create_offer(make_local_params());
    std::string text = sdp::serialize(offer);
    print_sdp("our offer", text);
    server->ws_send(id, "{\"type\":\"offer\",\"sdp\":" + json::quote(text) + "}");
    std::printf("-> offer sent, waiting for the answer\n");
    pending_offer = offer;
    start_ice(id, offer, ice::Role::Controlling);  // we offer: we are controlling
  };

  WebServer::Handlers h;
  h.on_http = [&](const http::Request& req, const SocketAddr&) {
    if (req.method != "GET") return http::text_response(405, "Method Not Allowed", "only GET here\n");
#ifdef ESP_PLATFORM
    return embedded_file(req.path());
#else
    return http::file_response(root, req.path());
#endif
  };
  h.accept_ws = [](const http::Request& req) { return req.path() == "/ws"; };

  h.on_ws_open = [&](ClientId id, const http::Request&) {
    if (viewer != -1) {
      server->ws_send(id, "{\"type\":\"full\"}");
      return server->ws_close(id, ws::kCloseNormal, "busy");
    }
    viewer = id;
    std::printf("viewer #%d connected\n", id);
    // Same message the relay of Step 12 sent: "there is a peer in this room" — us.
    server->ws_send(id, "{\"type\":\"welcome\",\"peers\":1}");
    if (call_on_connect) send_offer(id);  // flow 3: the camera starts the session
  };

  h.on_ws_close = [&](ClientId id) {
    if (id != viewer) return;
    viewer = -1;
    pending_offer.reset();
    agent.reset();  // closes the candidate sockets
    std::printf("viewer #%d left\n", id);
  };

  h.on_ws_message = [&](ClientId id, bool is_text, const std::string& text) {
    if (id != viewer || !is_text) return;

    // ---- JSON -> message ---------------------------------------------------------
    auto msg = json::parse(text);
    if (!msg || !msg->is_object()) {
      std::printf("<- not a JSON object, ignored\n");
      return;
    }
    std::string type = msg->str("type");

    if (type == "offer") {
      // ---- SDP text -> structs (Step 13) -------------------------------------------
      std::string offer_text = msg->str("sdp");
      std::string error;
      auto offer = sdp::parse(offer_text, &error);
      if (!offer) {
        std::printf("<- offer with invalid SDP: %s\n", error.c_str());
        return;
      }
      std::printf("\n<- offer: %zu bytes of SDP, %zu media section(s)\n", offer_text.size(), offer->media.size());

      // ---- offer + what we can do -> answer --------------------------------------------
      sdp::LocalParams local = make_local_params();
      std::vector<std::string> notes;
      auto answer = sdp::create_answer(*offer, local, &error, &notes);
      if (!answer) {
        std::printf("   cannot answer: %s\n", error.c_str());
        return;
      }
      for (const std::string& n : notes) std::printf("   %s\n", n.c_str());

      // ---- structs -> SDP text -> JSON ----------------------------------------------------
      std::string answer_text = sdp::serialize(*answer);
      print_sdp("our answer", answer_text);
      server->ws_send(id, "{\"type\":\"answer\",\"sdp\":" + json::quote(answer_text) + "}");
      std::printf("-> answer sent\n");
      pending_offer.reset();  // their offer replaces ours, if we had one out
      start_ice(id, *answer, ice::Role::Controlled);  // they offered: they are controlling
      apply_remote_ice(*offer);

    } else if (type == "answer") {
      if (!pending_offer) {
        std::printf("<- answer, but we have no offer out: ignored\n");
        return;
      }
      std::string answer_text = msg->str("sdp");
      std::string error;
      auto answer = sdp::parse(answer_text, &error);
      if (!answer) {
        std::printf("<- answer with invalid SDP: %s\n", error.c_str());
        return;
      }
      print_sdp("their answer", answer_text);
      std::vector<std::string> notes;
      if (!sdp::check_answer(*pending_offer, *answer, &error, &notes)) {
        std::printf("   answer does not fit our offer: %s\n", error.c_str());
        return;
      }
      for (const std::string& n : notes) std::printf("   %s\n", n.c_str());
      std::printf("   negotiation complete (signalingState stable on both sides)\n");
      pending_offer.reset();
      // Chrome's checks may have arrived BEFORE this answer (they need only our
      // password, which was in our offer) and were answered already. Only now
      // do we know Chrome's password and can send our own.
      if (agent) apply_remote_ice(*answer);

    } else if (type == "candidate") {
      const json::Value* c = msg->get("candidate");
      if (!c || c->is_null())
        std::printf("<- candidate: end of candidates\n");
      else {
        std::string line = c->str("candidate"), error;
        auto cand = ice::parse_candidate(line, &error);
        if (!cand) {
          std::printf("<- candidate we cannot read (%s): %s\n", error.c_str(), line.c_str());
          return;
        }
        // Chrome hides its LAN address behind a random mDNS name "<uuid>.local"
        // (privacy: a web page must not learn your local IP). We do not resolve
        // it: the real address shows up as the source of Chrome's first check.
        std::string why;
        if (!agent) {
          std::printf("<- candidate: %s   (no session, ignored)\n", cand->to_string().c_str());
        } else if (agent->add_remote_candidate(*cand, &why)) {
          std::printf("<- candidate: %s, priority %u   (paired with our bases)\n", cand->to_string().c_str(),
                      unsigned(cand->priority));  // uint32_t is "unsigned long" on the P4
        } else {
          std::printf("<- candidate: %s   (not usable: %s)\n", cand->to_string().c_str(), why.c_str());
        }
      }

    } else if (type == "request-offer") {
      std::printf("\n<- request-offer   (Matter: SolicitOffer)\n");
      send_offer(id);  // flow 2

    } else if (type == "bye") {
      std::printf("<- bye\n");
      agent.reset();

    } else {
      std::printf("<- unknown message type \"%s\", ignored\n", type.c_str());
    }
  };

  WebServer ws_server(loop, h);
  server = &ws_server;
  if (!ws_server.listen(port)) return 1;
  std::printf("peer (a camera) on http://localhost:%u/call.html?role=viewer\n", port);

  loop.run();
  return 0;
}

#ifndef ESP_PLATFORM
int main(int argc, char** argv) { return peer_main(argc, argv); }
#endif
