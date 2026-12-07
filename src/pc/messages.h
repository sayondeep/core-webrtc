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

// Step 38 — WHICH SESSION a message belongs to. A camera serves several
// viewers at once; every message names its session.
//
// A SessionId is a HANDLE LOCAL TO THE DEVICE, chosen by the signaling part
// (it knows who is calling) and unique among that part's live sessions. It
// has no meaning outside the device, and it names ONE CALL ATTEMPT: a viewer
// who starts again gets a new one, so a late "bye" for the old attempt can
// never end the new call.
//
// It is NOT Matter's WebRTCSessionID, though both are 16 bits: Matter's ids
// are allocated per node (every node counts from 0), and in the camera-
// initiated flow the controller allocates the id only after our offer exists.
// The Matter adapter (Step 39) keeps a table: handle <-> (cluster role,
// fabric, peer node, WebRTCSessionID).
//
// 0 is an ordinary id: "the default session", what a program with one
// session at a time uses without thinking about it (two streamers wired back
// to back in the tests). A signaling part that hands out ids skips 0.
using SessionId = uint16_t;

// Why a session ended (in Bye). Our own numbers, part of the wire format:
// never renumber, only add. NOT Matter's WebRTCEndReasonEnum; its adapter
// maps with a table (Hangup <-> UserHangup, OutOfResources <-> OutOfResources,
// Replaced <-> Replaced, SetupTimeout -> InviteTimeout, ...).
enum class EndReason : uint8_t {
  Unknown = 0,         // not said (a viewer that vanished, an older sender)
  Hangup = 1,          // the other side ended the call on purpose
  OutOfResources = 2,  // refused: the camera already serves as many viewers as it can
  Replaced = 3,        // the same viewer started a new call attempt
  Failed = 4,          // negotiation, ICE or DTLS failed; or the path was lost (consent expired)
  SetupTimeout = 5,    // the session never became "connected" in time
};
const char* reason_name(EndReason r);  // "hangup", "out-of-resources", ... (also the JSON spelling)

// The numbers are part of the wire format (pc/wire.h): never renumber, only add.
enum class MessageType : uint8_t {
  Offer = 1,            // sdp
  Answer = 2,           // sdp
  Candidate = 3,        // candidate
  EndOfCandidates = 4,  // the sender has no more candidates
  RequestOffer = 5,     // viewer -> camera: "please send me an offer" (Matter: SolicitOffer)
  Bye = 6,              // the session is over: reason. Either side may say it (Step 38: the
                        // camera too — a refused viewer, a session that failed or timed out)
  // Step 17b — only between the two parts, never to the viewer; no session:
  IceServers = 7,       // signaling -> streamer: ICE servers + policy for the sessions that follow
                        // (the device's default; per-session servers come with TURN, Step 51)
  Ready = 8,            // streamer -> signaling: "I am up, send me sessions": epoch, max_sessions
  Hello = 9,            // signaling -> streamer, the answer to Ready: epoch (Step 38)
};

const char* type_name(MessageType t);

struct Message {
  MessageType type = MessageType::Bye;
  SessionId session = 0;   // every type except IceServers, Ready, Hello (there: 0, ignored)
  std::string sdp;         // Offer, Answer
  IceCandidate candidate;  // Candidate
  EndReason reason = EndReason::Unknown;  // Bye
  // IceServers (in a product they come from the cloud service or the Matter
  // command, i.e. through signaling — the streamer cannot know them itself)
  std::vector<ice::StunServer> stun_servers;
  ice::TransportPolicy policy = ice::TransportPolicy::All;
  // Ready, Hello (Step 38) — "which life of the program is this?" Each part
  // picks a random number when it starts and announces it whenever the link
  // comes up. The same number as before: only the link bounced, the sessions
  // on both sides still match. A different number: the other program was
  // restarted and has forgotten every session — end the ones it left behind
  // (the streamer its orphans, the signaling part tells its viewers).
  uint32_t epoch = 0;
  // Ready: how many sessions the streamer serves at once (0: it did not say),
  // so the signaling part can refuse a viewer early.
  uint8_t max_sessions = 0;
};

}  // namespace wr::pc
