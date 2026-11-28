// signaling_server — Step 12: the channel two peers use to set up a call.
//
//   ./build/signaling_server              (port 8080, serves ./web)
//   open http://localhost:8080/both.html  (camera and viewer side by side)
//
// WHAT SIGNALING IS
//   Before two peers can send media they must exchange three things:
//     1. an OFFER   — "here is what I can send/receive" (SDP, includes ICE ufrag/pwd
//                     and the DTLS certificate fingerprint)
//     2. an ANSWER  — the other side's SDP, chosen to match the offer
//     3. CANDIDATES — the addresses each side can be reached at (Steps 2–7)
//   WebRTC deliberately does NOT say how these travel. Any reliable channel works:
//   here a WebSocket, on a Matter camera the Matter commands ProvideOffer / Answer /
//   ICECandidates over the CASE session.
//
// WHAT THIS SERVER DOES — AND DOES NOT
//   It is a RELAY. Peers join a room (ws://host/ws?room=NAME, two peers per room);
//   whatever one peer sends is forwarded, unchanged, to the other. The server never
//   looks inside the SDP and never sees media: once the peers have each other's
//   candidates, audio/video flows directly between them (UDP), not through here.
//
// THE MESSAGES (JSON; each maps one to one to a browser object or a Matter command)
//   {"type":"offer","sdp":"v=0\r\n..."}         RTCSessionDescription   ProvideOffer / Offer
//   {"type":"answer","sdp":"v=0\r\n..."}        RTCSessionDescription   Answer / ProvideAnswer
//   {"type":"candidate","candidate":{...}}      RTCIceCandidate         ProvideICECandidates / ICECandidates
//   {"type":"candidate","candidate":null}       end of candidates
//   {"type":"request-offer"}                    "please send me an offer"  SolicitOffer
//   {"type":"bye"}                              hang up                 EndSession / End
//
//   Sent by the server itself:
//   {"type":"welcome","peers":N}   to a peer that just joined (N = peers already there)
//   {"type":"peer-joined"}  {"type":"peer-left"}  {"type":"full"}

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "core/loop.h"
#include "ws/server.h"

using namespace wr;
using ClientId = WebServer::ClientId;

static constexpr size_t kMaxPeersPerRoom = 2;
static constexpr size_t kMaxMessageBytes = 64 * 1024;  // a big SDP is a few kB

// The server relays without parsing. For the LOG only, peek at the value of the
// "type" key. (A real JSON parser arrives when our own C++ peer has to read
// these messages instead of a browser.)
static std::string peek_type(const std::string& msg) {
  size_t k = msg.find("\"type\"");
  if (k == std::string::npos) return "";
  size_t colon = msg.find(':', k);
  if (colon == std::string::npos) return "";
  size_t open = msg.find('"', colon);
  if (open == std::string::npos) return "";
  size_t close = msg.find('"', open + 1);
  if (close == std::string::npos) return "";
  return msg.substr(open + 1, close - open - 1);
}

static bool known_type(const std::string& t) {
  return t == "offer" || t == "answer" || t == "candidate" || t == "bye" || t == "request-offer";
}

// Room names come from the URL — untrusted. Keep them short and boring.
static bool valid_room(const std::string& r) {
  if (r.empty() || r.size() > 32) return false;
  for (char c : r)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
      return false;
  return true;
}

int main(int argc, char** argv) {
  uint16_t port = 8080;
  std::string root = "web";
  bool verbose = false;
  int positional = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--verbose") == 0) verbose = true;
    else if (positional++ == 0) port = uint16_t(std::atoi(argv[i]));
    else root = argv[i];
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  EventLoop loop;
  WebServer* server = nullptr;

  std::map<std::string, std::vector<ClientId>> rooms;  // room name -> peers in it
  std::map<ClientId, std::string> room_of;             // peer -> its room

  // Everyone in `id`'s room except `id`. A COPY: sending can drop a dead peer,
  // which changes `rooms` while we would still be walking it.
  auto others = [&](ClientId id) {
    std::vector<ClientId> out;
    auto r = room_of.find(id);
    if (r == room_of.end()) return out;
    for (ClientId p : rooms[r->second])
      if (p != id) out.push_back(p);
    return out;
  };

  WebServer::Handlers h;

  h.on_http = [&](const http::Request& req, const SocketAddr&) {
    if (req.method != "GET") return http::text_response(405, "Method Not Allowed", "only GET here\n");
    return http::file_response(root, req.path());
  };

  h.accept_ws = [](const http::Request& req) { return req.path() == "/ws"; };

  h.on_ws_open = [&](ClientId id, const http::Request& req) {
    std::string room = req.query("room");
    if (room.empty()) room = "demo";
    if (!valid_room(room)) return server->ws_close(id, ws::kCloseProtocolError, "bad room name");

    std::vector<ClientId>& peers = rooms[room];
    if (peers.size() >= kMaxPeersPerRoom) {
      std::printf("[room %s] #%d refused: room is full\n", room.c_str(), id);
      server->ws_send(id, "{\"type\":\"full\"}");
      return server->ws_close(id, ws::kCloseNormal, "room full");
    }

    size_t already = peers.size();
    peers.push_back(id);
    room_of[id] = room;
    std::printf("[room %s] #%d joined (%zu in room)\n", room.c_str(), id, peers.size());

    server->ws_send(id, "{\"type\":\"welcome\",\"peers\":" + std::to_string(already) + "}");
    for (ClientId p : others(id)) server->ws_send(p, "{\"type\":\"peer-joined\"}");
  };

  h.on_ws_message = [&](ClientId id, bool is_text, const std::string& msg) {
    auto r = room_of.find(id);
    if (r == room_of.end()) return;  // refused earlier, closing
    const std::string room = r->second;

    // Untrusted input: text only, bounded size, one of the known message types.
    if (!is_text || msg.size() > kMaxMessageBytes) return server->ws_close(id, ws::kCloseTooBig, "bad message");
    std::string type = peek_type(msg);
    if (!known_type(type)) {
      std::printf("[room %s] #%d sent unknown type \"%s\" — dropped\n", room.c_str(), id, type.c_str());
      return;
    }

    std::vector<ClientId> to = others(id);
    if (to.empty()) {
      std::printf("[room %s] #%d %-13s — nobody else in the room, dropped\n", room.c_str(), id, type.c_str());
      return;
    }
    for (ClientId p : to) {
      std::printf("[room %s] #%d -> #%d  %-13s %5zu bytes\n", room.c_str(), id, p, type.c_str(), msg.size());
      server->ws_send(p, msg);  // forwarded byte for byte
    }
  };

  h.on_ws_close = [&](ClientId id) {
    auto r = room_of.find(id);
    if (r == room_of.end()) return;
    std::string room = r->second;
    std::vector<ClientId> remaining = others(id);

    std::vector<ClientId>& peers = rooms[room];
    peers.erase(std::remove(peers.begin(), peers.end(), id), peers.end());
    room_of.erase(id);
    if (peers.empty()) rooms.erase(room);
    std::printf("[room %s] #%d left (%zu in room)\n", room.c_str(), id, remaining.size());

    // The peer may have vanished without saying "bye" (tab closed, Wi-Fi gone).
    for (ClientId p : remaining) server->ws_send(p, "{\"type\":\"peer-left\"}");
  };

  WebServer ws_server(loop, h);
  server = &ws_server;
  ws_server.verbose = verbose;
  if (!ws_server.listen(port)) return 1;
  std::printf("signaling on ws://localhost:%u/ws?room=NAME\n", port);
  std::printf("open  http://localhost:%u/both.html   (camera + viewer side by side)\n", port);
  std::printf("  or  http://localhost:%u/call.html?role=camera  and  ...?role=viewer  in two windows\n", port);

  loop.run();
  return 0;
}
