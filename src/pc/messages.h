// pc/messages.h — the vocabulary of the link protocol: what the signaling
// part and the streaming part say to each other (pc/parts.h), and what
// pc/wire.h turns into bytes.
//
// PLAIN DATA ONLY: strings, numbers, enums. Nothing here may include the
// WebRTC stack (DTLS, ICE sockets, SDP code, SRTP). That is the point of this
// header: a program that only SPEAKS the protocol — the signaling side on a
// small chip, a test tool, someone else's camera — builds against it and the
// link library (wr_link), without the stack. The build checks it: the
// `signaling` program links wr_signaling -> wr_link -> wr_base, never wr.
//
// The PeerConnection API uses the same types (SessionDescription, IceCandidate),
// so what a bridge carries is exactly what the API takes.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ice/servers.h"

namespace wr::pc {

enum class SdpType { Offer, Answer };

// RTCSessionDescription
struct SessionDescription {
  SdpType type = SdpType::Offer;
  std::string sdp;
};

// RTCIceCandidateInit — what a browser's candidate.toJSON() holds.
struct IceCandidate {
  std::string candidate;  // "candidate:1 1 udp 2130706431 192.168.0.105 50000 typ host"
  std::string sdp_mid;    // which media section (with BUNDLE: the first)
  int sdp_mline_index = 0;
  std::string username_fragment;  // the ICE session it belongs to
};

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

}  // namespace wr::pc
