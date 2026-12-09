// control_plane.h — our client for the KVS signaling service's control plane (Step R3c).
//
// Amazon's Kinesis Video Streams runs WebRTC SIGNALING as a cloud service: a
// "signaling channel" is a meeting point where one MASTER (the camera) and
// viewers exchange offers, answers and candidates. The RainMaker app opens the
// channel "esp-v1-<node id>" as a viewer; the camera must join it as master.
// No KVS code runs here: these are plain HTTPS calls, signed with SigV4 (R2),
// over our HTTPS client (R3b).
//
// Before the camera can listen on the channel (the WebSocket, R4), three calls,
// all POST with a JSON body, all signed for the service "kinesisvideo":
//
//   1. DescribeSignalingChannel        kinesisvideo.<region>.amazonaws.com
//        {"ChannelName": "esp-v1-..."}  -> the channel's ARN (its full AWS name)
//        (not there yet: CreateSignalingChannel, then describe until ACTIVE)
//   2. GetSignalingChannelEndpoint     same host
//        {"ChannelARN", Protocols WSS + HTTPS, Role MASTER}
//        -> the channel's OWN hosts: "wss://m-....kinesisvideo..." for the
//           WebSocket, "https://r-....kinesisvideo..." for the next call
//   3. GetIceServerConfig              the channel's HTTPS host, /v1/get-ice-server-config
//        {"ChannelARN", "ClientId", "Service": "TURN"}
//        -> TURN servers with a username and password that expire (Ttl, ~5 min)
//
// An AWS error comes back as an HTTP status with the error's name in the
// "x-amzn-ErrorType" header (or "__type" in the JSON) and a "message":
// 403 + "InvalidSignatureException" means our SigV4 is wrong; 403 +
// "AccessDeniedException" means these credentials may not do that; 404 +
// "ResourceNotFoundException" means no such channel.
//
// The JSON bodies and paths follow what the KVS WebRTC C SDK sends
// (src/source/Signaling/LwsApiCalls.h: read as a reference, never linked).

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "aws/sigv4.h"
#include "core/bytes.h"
#include "core/loop.h"
#include "http/http.h"
#include "http/https_client.h"

namespace wr::kvs {

struct IceServer {
  std::vector<std::string> uris;  // "turn:1-2-3-4.t-....kinesisvideo....:443?transport=udp", "turns:..."
  std::string username;           // short-lived: never logged
  std::string password;
  int ttl_seconds = 0;
};

struct Channel {
  std::string name;
  std::string arn;             // "arn:aws:kinesisvideo:us-east-1:<account>:channel/<name>/<id>"
  std::string https_endpoint;  // "https://r-....kinesisvideo.us-east-1.amazonaws.com"
  std::string wss_endpoint;    // "wss://m-....kinesisvideo.us-east-1.amazonaws.com" (R4)
  std::vector<IceServer> ice_servers;
};

// ---- the pure parts (no network; unit-tested) --------------------------------

std::string describe_body(const std::string& channel_name);
std::string create_body(const std::string& channel_name);
std::string endpoint_body(const std::string& channel_arn);
std::string ice_config_body(const std::string& channel_arn, const std::string& client_id);

// Each reads one answer; false and `error` if a field we need is missing.
bool parse_describe(const std::string& json, std::string* arn, std::string* status, std::string* error);
bool parse_create(const std::string& json, std::string* arn, std::string* error);
bool parse_endpoints(const std::string& json, Channel* channel, std::string* error);
bool parse_ice_servers(const std::string& json, std::vector<IceServer>* servers, std::string* error);

// "404 ResourceNotFoundException: The requested channel is not found ..." —
// the status, AWS's error name and its message, for logs and decisions.
std::string aws_error(const http::Response& r);
// The error name alone ("ResourceNotFoundException"), "" if none.
std::string aws_error_type(const http::Response& r);

// "https://r-abc.kinesisvideo.us-east-1.amazonaws.com" -> "r-abc.kinesisvideo.us-east-1.amazonaws.com"
std::string host_of(const std::string& url);

// A POST with a JSON body, signed (SigV4 header form) for "kinesisvideo".
http::Request signed_post(const std::string& host, const std::string& path, const std::string& body,
                          const aws::Credentials& credentials, const std::string& region, int64_t unix_seconds);

// ---- the calls, in order, on the event loop ----------------------------------

class ControlPlane {
 public:
  struct Config {
    std::string region;        // "us-east-1"
    std::string channel_name;  // "esp-v1-<node id>"
    aws::Credentials credentials;
    std::vector<Bytes> trust_roots;           // aws::amazon_root_ca1()
    std::string client_id = "ProducerMaster"; // the master's id, as the KVS SDK names it
    std::function<int64_t()> clock;           // seconds since 1970 (UTC); default: std::time
    std::function<void(const std::string&)> log;  // progress, one line per call (optional)
  };
  using Done = std::function<void(bool ok, const Channel& channel, const std::string& error)>;

  ControlPlane(EventLoop& loop, Config config);
  ~ControlPlane();

  // Describe (create if missing) -> endpoints -> ICE servers; done() once.
  void start(Done done);

 private:
  void describe();
  void create();
  void endpoints();
  void ice_servers();
  void post(http::HttpsClient& client, const std::string& host, const std::string& path, const std::string& body,
            std::function<void(const http::Response&)> on_response);
  void finish(bool ok, const std::string& error);
  void say(const std::string& line);

  EventLoop& loop_;
  Config config_;
  Done done_;
  Channel channel_;
  int describes_left_ = 0;  // after a create: describe until ACTIVE
  std::unique_ptr<http::HttpsClient> control_;  // kinesisvideo.<region>.amazonaws.com
  std::unique_ptr<http::HttpsClient> channel_https_;  // the channel's own HTTPS host
  EventLoop::TimerId retry_timer_ = 0;
};

}  // namespace wr::kvs
