// peer — Step 14: OUR C++ code takes the place of one browser.
//
//   ./build/peer [port] [web root] [--call]        (port 8080, serves ./web)
//   ESP32-P4: esp32/peer (same code, port 80, page served from flash)
//   open http://localhost:8080/call.html?role=viewer
//
//   button 1 "I send the offer"        -> we ANSWER Chrome's offer
//   button 2 "Ask the camera ..."      -> we write an OFFER, Chrome answers
//   --call                             -> we send an offer as soon as a viewer connects
//
// In Step 12 two browser pages talked through a relay. Here the page talks to
// THIS program: it is the web server, the signaling end point and (step by
// step) the WebRTC peer — a camera that will send H.264 video.
//
// What works after this step:
//   - reads an "offer" (JSON -> SDP -> structs) and answers it
//   - writes an "offer" and checks the "answer" that comes back
//   - in both directions Chrome reaches signalingState "stable"
// What does not work yet, and what you will see because of it:
//   - no candidates from us, no replies to Chrome's ICE checks (Steps 15-17)
//     -> Chrome stays at iceConnectionState "new"/"checking", then gives up
//   - the DTLS fingerprint in the answer is a random placeholder (certificate: A5)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/json.h"
#include "core/loop.h"
#include "ice/credentials.h"
#include "platform/platform.h"
#include "sdp/negotiate.h"
#include "sdp/sdp.h"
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
  int positional = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--call") == 0) call_on_connect = true;
    else if (positional++ == 0) port = uint16_t(std::atoi(argv[i]));
    else root = argv[i];
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  EventLoop loop;
  WebServer* server = nullptr;
  ClientId viewer = -1;  // one viewer at a time for now

  // The offer we sent and are waiting to see answered (JSEP: "have-local-offer").
  std::optional<sdp::Session> pending_offer;

  auto send_offer = [&](ClientId id) {
    sdp::Session offer = sdp::create_offer(make_local_params());
    std::string text = sdp::serialize(offer);
    print_sdp("our offer", text);
    server->ws_send(id, "{\"type\":\"offer\",\"sdp\":" + json::quote(text) + "}");
    std::printf("-> offer sent, waiting for the answer\n");
    pending_offer = offer;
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

    } else if (type == "candidate") {
      const json::Value* c = msg->get("candidate");
      if (!c || c->is_null())
        std::printf("<- candidate: end of candidates\n");
      else
        std::printf("<- candidate: %s   (not used until Step 16)\n", c->str("candidate").c_str());

    } else if (type == "request-offer") {
      std::printf("\n<- request-offer   (Matter: SolicitOffer)\n");
      send_offer(id);  // flow 2

    } else if (type == "bye") {
      std::printf("<- bye\n");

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
