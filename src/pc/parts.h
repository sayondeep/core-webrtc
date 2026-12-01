// pc/parts.h — the two PARTS of a WebRTC device, and the messages between them.
//
//   SIGNALING part                              STREAMING part
//   talks to the outside world:                 does the WebRTC work:
//   who is calling, are they allowed,           SDP, ICE, (later) DTLS, SRTP,
//   carry messages to and from them             camera, encoder, RTP
//   e.g. WebSocket harness, Matter,             one implementation: LocalStreamer
//        a cloud service                        (pc/local_streamer.h)
//
// The two never call each other directly. Each only sees "this message is for
// you" and "I have a message for the other side":
//
//        viewer  <~~~>  Signaling  ---- Message ---->  Streamer
//                                  <--- Message -----
//
// Why so strict? Because then the two parts can live
//   TOGETHER  in one program (connect() below wires them with plain calls), or
//   SPLIT     in two programs / on two chips, with a "bridge" on each side that
//             forwards the same Messages over a link (Step 17b) —
// and neither part can tell the difference. An always-on small chip can hold
// the signaling connection while the big chip with the camera sleeps.
//
// The messages are the ones of Step 12 — the same set a Matter camera uses
// (ProvideOffer/Offer, Answer, ICECandidates, SolicitOffer, End).

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "pc/peer_connection.h"

namespace wr::pc {

// The numbers are part of the wire format (pc/wire.h): never renumber, only add.
enum class MessageType : uint8_t {
  Offer = 1,            // sdp
  Answer = 2,           // sdp
  Candidate = 3,        // candidate
  EndOfCandidates = 4,  // the sender has no more candidates
  RequestOffer = 5,     // viewer -> camera: "please send me an offer" (Matter: SolicitOffer)
  Bye = 6,              // the session is over (also: the viewer disappeared)
  // Step 17b — only between the two parts, never to the viewer:
  IceServers = 7,       // signaling -> streamer: ICE servers + policy for the sessions that follow
  Ready = 8,            // streamer -> signaling: "I am up, send me sessions"
};

const char* type_name(MessageType t);

struct Message {
  MessageType type = MessageType::Bye;
  std::string sdp;         // Offer, Answer
  IceCandidate candidate;  // Candidate
  // IceServers (in a product they come from the cloud service or the Matter
  // command, i.e. through signaling — the streamer cannot know them itself)
  std::vector<ice::StunServer> stun_servers;
  ice::TransportPolicy policy = ice::TransportPolicy::All;
};

// The signaling part, as the streaming part sees it.
class Signaling {
 public:
  virtual ~Signaling() = default;
  // Deliver a message to the remote peer (the viewer).
  virtual void send(const Message& m) = 0;
  // A message from the remote peer arrived. Set by whoever wires the parts.
  std::function<void(const Message&)> on_message;
};

// The streaming part, as the signaling part sees it.
class Streamer {
 public:
  virtual ~Streamer() = default;
  // A message from the remote peer, brought by signaling.
  virtual void handle(const Message& m) = 0;
  // The streamer has a message for the remote peer. Set by whoever wires the parts.
  std::function<void(const Message&)> on_message;
};

// TOGETHER: wire the two parts inside one program. `tap` sees every message
// that crosses (true = from the viewer towards the streamer) — for logs.
inline void connect(Signaling& signaling, Streamer& streamer,
                    std::function<void(bool to_streamer, const Message&)> tap = nullptr) {
  signaling.on_message = [&streamer, tap](const Message& m) {
    if (tap) tap(true, m);
    streamer.handle(m);
  };
  streamer.on_message = [&signaling, tap](const Message& m) {
    if (tap) tap(false, m);
    signaling.send(m);
  };
}

}  // namespace wr::pc
