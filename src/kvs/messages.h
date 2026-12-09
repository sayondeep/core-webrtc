// messages.h — what travels on a KVS signaling channel's WebSocket (Step R4b).
//
// 1. THE URL. The master (the camera) connects to the channel's WSS endpoint
//    (from GetSignalingChannelEndpoint, R3c) with a PRESIGNED URL: the SigV4
//    signature travels as query parameters, because a WebSocket handshake
//    cannot carry an Authorization header from every kind of client:
//
//      GET /?X-Amz-Algorithm=AWS4-HMAC-SHA256
//           &X-Amz-ChannelARN=arn%3Aaws%3Akinesisvideo%3A...     <- which channel
//           &X-Amz-Credential=...&X-Amz-Date=...&X-Amz-Expires=299
//           &X-Amz-Security-Token=...&X-Amz-SignedHeaders=host
//           &X-Amz-Signature=<64 hex>
//
//    No X-Amz-ClientId: that is how the service knows this is the MASTER
//    (a viewer adds its client id). The URL is a credential until it expires:
//    it is never logged.
//
// 2. WHAT ARRIVES. Each WebSocket text message is JSON:
//
//      {"senderClientId":"<viewer's id>",
//       "messageType":"SDP_OFFER" | "ICE_CANDIDATE" | "SDP_ANSWER"
//                   | "GO_AWAY" | "RECONNECT_ICE_SERVER" | "STATUS_RESPONSE",
//       "messagePayload":"<base64>",
//       "statusResponse":{"correlationId","errorType","statusCode","description"}}
//
//    The payload, base64-decoded, is the JSON a browser's WebRTC API produces:
//      SDP_OFFER      {"type":"offer","sdp":"v=0\r\n..."}
//      ICE_CANDIDATE  {"candidate":"candidate:...","sdpMid":"0","sdpMLineIndex":0}
//    The service only relays it; it never looks inside.
//
//    An EMPTY text message is the service's acknowledgement of one WE sent.
//    GO_AWAY: the service will close this connection soon (reconnect).
//    RECONNECT_ICE_SERVER: the TURN servers are about to expire (ask again).
//    STATUS_RESPONSE: the service's verdict on a message WE sent (R5).
//
// 3. WHAT WE SEND (Step R5a). The same envelope the other way round, with an
//    "action" instead of a type, and the viewer it is for:
//
//      {"action":"SDP_ANSWER" | "ICE_CANDIDATE",
//       "recipientClientId":"<viewer's id>",
//       "messagePayload":"<base64 of the same JSON a browser would send>",
//       "correlationId":"<ours>"}       <- optional: the service names it in a
//                                          STATUS_RESPONSE if it refuses the message

#pragma once

#include <cstdint>
#include <string>

#include "aws/sigv4.h"

namespace wr::kvs {

// The path and query of the master's presigned URL ("/?X-Amz-...").
// AWS allows at most 299 s between signing and connecting.
std::string master_wss_target(const std::string& wss_host, const std::string& channel_arn,
                              const aws::Credentials& credentials, const std::string& region,
                              int64_t unix_seconds, int expires_seconds = 299);

struct Incoming {
  enum class Type { offer, answer, candidate, go_away, reconnect_ice_server, status, unknown };
  Type type = Type::unknown;
  std::string type_name;  // as sent: "SDP_OFFER"
  std::string sender;     // the viewer's client id: answers and candidates go back to it
  std::string payload;    // base64-decoded (JSON text)

  std::string sdp;        // offer, answer
  std::string candidate;  // candidate: "candidate:842163049 1 udp ..."
  std::string sdp_mid;
  int sdp_mline_index = -1;

  // status
  std::string correlation_id, error_type, status_code, description;
};

// One WebSocket text message. False and `error`: not JSON, no messageType, a
// payload that is not base64, or an offer/candidate without its field.
bool parse_incoming(const std::string& text, Incoming* out, std::string* error);

// One WebSocket text message to the service. `payload_json` is base64-encoded
// into it. `correlation_id`: letters, digits, '_', '.', '-'; "" = none.
std::string outgoing(const std::string& action, const std::string& recipient_client_id,
                     const std::string& payload_json, const std::string& correlation_id = "");
// The payloads: what RTCSessionDescription / RTCIceCandidate look like as JSON.
std::string answer_payload(const std::string& sdp);  // {"type":"answer","sdp":"..."}
std::string candidate_payload(const std::string& candidate, const std::string& sdp_mid, int sdp_mline_index);

}  // namespace wr::kvs
