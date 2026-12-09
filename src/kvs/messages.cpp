// messages.cpp — the KVS signaling channel's URL and messages (Step R4b). See messages.h.

#include "kvs/messages.h"

#include "core/base64.h"
#include "core/json.h"

namespace wr::kvs {

std::string master_wss_target(const std::string& wss_host, const std::string& channel_arn,
                              const aws::Credentials& credentials, const std::string& region,
                              int64_t unix_seconds, int expires_seconds) {
  aws::Request r;
  r.method = "GET";
  r.path = "/";
  r.query = {{"X-Amz-ChannelARN", channel_arn}};
  r.headers = {{"Host", wss_host}};  // the only signed header: the WebSocket's own headers are not signed
  if (!aws::presign(r, credentials, {region, "kinesisvideo"}, aws::amz_date(unix_seconds), expires_seconds)) return "";
  // The same encoding and order the signature was made over.
  return "/?" + aws::canonical_query(r.query);
}

bool parse_incoming(const std::string& text, Incoming* out, std::string* error) {
  *out = Incoming{};
  auto v = json::parse(text);
  if (!v || !v->is_object()) {
    *error = "not a JSON object";
    return false;
  }
  out->type_name = v->str("messageType");
  out->sender = v->str("senderClientId");
  if (out->type_name.empty()) {
    *error = "no messageType";
    return false;
  }

  if (const json::Value* status = v->get("statusResponse"); status && status->is_object()) {
    out->correlation_id = status->str("correlationId");
    out->error_type = status->str("errorType");
    out->status_code = status->str("statusCode");
    out->description = status->str("description");
  }

  const std::string encoded = v->str("messagePayload");
  if (!encoded.empty()) {
    auto decoded = base64_decode(encoded);
    if (!decoded) {
      *error = "messagePayload is not base64";
      return false;
    }
    out->payload.assign(decoded->begin(), decoded->end());
  }

  using Type = Incoming::Type;
  if (out->type_name == "SDP_OFFER" || out->type_name == "SDP_ANSWER") {
    out->type = out->type_name == "SDP_OFFER" ? Type::offer : Type::answer;
    auto p = json::parse(out->payload);  // {"type":"offer","sdp":"..."}
    if (!p || p->str("sdp").empty()) {
      *error = out->type_name + " without an sdp";
      return false;
    }
    out->sdp = p->str("sdp");
  } else if (out->type_name == "ICE_CANDIDATE") {
    out->type = Type::candidate;
    auto p = json::parse(out->payload);  // {"candidate":"...","sdpMid":"0","sdpMLineIndex":0}
    if (!p || !p->is_object()) {
      *error = "ICE_CANDIDATE without a candidate object";
      return false;
    }
    out->candidate = p->str("candidate");  // "" = end of candidates
    out->sdp_mid = p->str("sdpMid");
    if (const json::Value* index = p->get("sdpMLineIndex"); index && index->type == json::Value::Type::Number) {
      out->sdp_mline_index = int(index->number);
    }
  } else if (out->type_name == "GO_AWAY") {
    out->type = Type::go_away;
  } else if (out->type_name == "RECONNECT_ICE_SERVER") {
    out->type = Type::reconnect_ice_server;
  } else if (out->type_name == "STATUS_RESPONSE") {
    out->type = Type::status;
  }
  return true;
}

std::string outgoing(const std::string& action, const std::string& recipient_client_id,
                     const std::string& payload_json, const std::string& correlation_id) {
  std::string out = "{\"action\":" + json::quote(action) + ",\"recipientClientId\":" + json::quote(recipient_client_id) +
                    ",\"messagePayload\":\"" +
                    base64_encode(reinterpret_cast<const uint8_t*>(payload_json.data()), payload_json.size()) + "\"";
  if (!correlation_id.empty()) out += ",\"correlationId\":" + json::quote(correlation_id);
  return out + "}";
}

std::string answer_payload(const std::string& sdp) {
  return "{\"type\":\"answer\",\"sdp\":" + json::quote(sdp) + "}";  // CR LF travel as \r\n
}

std::string candidate_payload(const std::string& candidate, const std::string& sdp_mid, int sdp_mline_index) {
  return "{\"candidate\":" + json::quote(candidate) + ",\"sdpMid\":" + json::quote(sdp_mid) +
         ",\"sdpMLineIndex\":" + std::to_string(sdp_mline_index) + "}";
}

}  // namespace wr::kvs
