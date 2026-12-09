// control_plane.cpp — the KVS signaling service's control plane (Step R3c). See control_plane.h.

#include "kvs/control_plane.h"

#include <ctime>

#include "core/json.h"

namespace wr::kvs {

namespace {

constexpr const char* kService = "kinesisvideo";
constexpr int kMessageTtlSeconds = 60;  // how long the service keeps an undelivered message (KVS default)

const json::Value* member(const json::Value& v, const char* key, json::Value::Type type) {
  const json::Value* m = v.get(key);
  return m && m->type == type ? m : nullptr;
}

}  // namespace

// ---- bodies -------------------------------------------------------------------

std::string describe_body(const std::string& channel_name) {
  return "{\"ChannelName\":" + json::quote(channel_name) + "}";
}

std::string create_body(const std::string& channel_name) {
  // SINGLE_MASTER: one camera, any number of viewers (the only type KVS has for WebRTC).
  return "{\"ChannelName\":" + json::quote(channel_name) +
         ",\"ChannelType\":\"SINGLE_MASTER\",\"SingleMasterConfiguration\":{\"MessageTtlSeconds\":" +
         std::to_string(kMessageTtlSeconds) + "}}";
}

std::string endpoint_body(const std::string& channel_arn) {
  return "{\"ChannelARN\":" + json::quote(channel_arn) +
         ",\"SingleMasterChannelEndpointConfiguration\":{\"Protocols\":[\"WSS\",\"HTTPS\"],\"Role\":\"MASTER\"}}";
}

std::string ice_config_body(const std::string& channel_arn, const std::string& client_id) {
  return "{\"ChannelARN\":" + json::quote(channel_arn) + ",\"ClientId\":" + json::quote(client_id) +
         ",\"Service\":\"TURN\"}";
}

// ---- answers ------------------------------------------------------------------

bool parse_describe(const std::string& text, std::string* arn, std::string* status, std::string* error) {
  // {"ChannelInfo":{"ChannelARN":"arn:...","ChannelName":"...","ChannelStatus":"ACTIVE", ...}}
  auto v = json::parse(text);
  const json::Value* info = v ? member(*v, "ChannelInfo", json::Value::Type::Object) : nullptr;
  if (!info || info->str("ChannelARN").empty()) {
    *error = "no ChannelInfo.ChannelARN in the answer";
    return false;
  }
  *arn = info->str("ChannelARN");
  *status = info->str("ChannelStatus");
  return true;
}

bool parse_create(const std::string& text, std::string* arn, std::string* error) {
  auto v = json::parse(text);  // {"ChannelARN":"arn:..."}
  if (!v || v->str("ChannelARN").empty()) {
    *error = "no ChannelARN in the answer";
    return false;
  }
  *arn = v->str("ChannelARN");
  return true;
}

bool parse_endpoints(const std::string& text, Channel* channel, std::string* error) {
  // {"ResourceEndpointList":[{"Protocol":"HTTPS","ResourceEndpoint":"https://r-..."},
  //                          {"Protocol":"WSS","ResourceEndpoint":"wss://m-..."}]}
  auto v = json::parse(text);
  const json::Value* list = v ? member(*v, "ResourceEndpointList", json::Value::Type::Array) : nullptr;
  if (!list) {
    *error = "no ResourceEndpointList in the answer";
    return false;
  }
  for (const json::Value& e : list->array) {
    if (e.str("Protocol") == "HTTPS") channel->https_endpoint = e.str("ResourceEndpoint");
    if (e.str("Protocol") == "WSS") channel->wss_endpoint = e.str("ResourceEndpoint");
  }
  if (channel->https_endpoint.empty() || channel->wss_endpoint.empty()) {
    *error = "the answer lacks the HTTPS or the WSS endpoint";
    return false;
  }
  return true;
}

bool parse_ice_servers(const std::string& text, std::vector<IceServer>* servers, std::string* error) {
  // {"IceServerList":[{"Password":"...","Ttl":300,"Uris":["turn:...","turns:..."],"Username":"..."}]}
  auto v = json::parse(text);
  const json::Value* list = v ? member(*v, "IceServerList", json::Value::Type::Array) : nullptr;
  if (!list) {
    *error = "no IceServerList in the answer";
    return false;
  }
  servers->clear();
  for (const json::Value& s : list->array) {
    IceServer server;
    if (const json::Value* uris = member(s, "Uris", json::Value::Type::Array)) {
      for (const json::Value& u : uris->array)
        if (u.is_string()) server.uris.push_back(u.string);
    }
    server.username = s.str("Username");
    server.password = s.str("Password");
    if (const json::Value* ttl = member(s, "Ttl", json::Value::Type::Number)) server.ttl_seconds = int(ttl->number);
    if (!server.uris.empty()) servers->push_back(std::move(server));
  }
  return true;  // an empty list is a valid answer (no TURN for this channel)
}

std::string aws_error_type(const http::Response& r) {
  // "x-amzn-ErrorType: ResourceNotFoundException:http://internal.amazon.com/..." -> the name
  std::string type;
  if (const std::string* h = r.header("x-amzn-ErrorType")) type = *h;
  if (type.empty()) {
    if (auto v = json::parse(r.body)) type = v->str("__type");  // "...#ResourceNotFoundException" in some answers
  }
  const size_t hash = type.rfind('#');
  if (hash != std::string::npos) type = type.substr(hash + 1);
  return type.substr(0, type.find(':'));
}

std::string aws_error(const http::Response& r) {
  std::string message;
  if (auto v = json::parse(r.body)) {
    message = v->str("message");
    if (message.empty()) message = v->str("Message");
  }
  std::string out = std::to_string(r.status);
  const std::string type = aws_error_type(r);
  if (!type.empty()) out += " " + type;
  if (!message.empty()) out += ": " + message;
  return out;
}

std::string host_of(const std::string& url) {
  size_t start = url.find("://");
  start = start == std::string::npos ? 0 : start + 3;
  return url.substr(start, url.find_first_of("/:", start) - start);
}

http::Request signed_post(const std::string& host, const std::string& path, const std::string& body,
                          const aws::Credentials& credentials, const std::string& region, int64_t unix_seconds) {
  aws::Request a;
  a.method = "POST";
  a.path = path;
  a.headers = {{"Host", host}, {"Content-Type", "application/json"}};
  a.body = body;
  aws::sign_headers(a, credentials, {region, kService}, aws::amz_date(unix_seconds));

  http::Request r;
  r.method = a.method;
  r.target = a.path;
  r.headers = a.headers;  // Host, Content-Type, X-Amz-Date, X-Amz-Security-Token, Authorization
  r.body = a.body;
  return r;
}

// ---- the flow -------------------------------------------------------------------

ControlPlane::ControlPlane(EventLoop& loop, Config config) : loop_(loop), config_(std::move(config)) {
  if (!config_.clock) config_.clock = [] { return int64_t(std::time(nullptr)); };
}

ControlPlane::~ControlPlane() {
  if (retry_timer_) loop_.cancel_timer(retry_timer_);
}

void ControlPlane::say(const std::string& line) {
  if (config_.log) config_.log(line);
}

void ControlPlane::start(Done done) {
  done_ = std::move(done);
  channel_ = Channel{};
  channel_.name = config_.channel_name;
  const std::string host = std::string(kService) + "." + config_.region + ".amazonaws.com";
  control_ = std::make_unique<http::HttpsClient>(loop_, http::HttpsConfig{host, 443, config_.trust_roots});
  describes_left_ = 10;  // a channel still CREATING: asked again each second, up to 10 s
  describe();
}

void ControlPlane::post(http::HttpsClient& client, const std::string& host, const std::string& path,
                        const std::string& body, std::function<void(const http::Response&)> on_response) {
  // Signed at the moment it is sent: the signature carries the time.
  const http::Request r = signed_post(host, path, body, config_.credentials, config_.region, config_.clock());
  client.request(r, [this, path, on_response](bool ok, const http::Response& response, const std::string& error) {
    if (!ok) return finish(false, path + ": " + error);
    on_response(response);
  });
}

void ControlPlane::describe() {
  const std::string host = std::string(kService) + "." + config_.region + ".amazonaws.com";
  post(*control_, host, "/describeSignalingChannel", describe_body(config_.channel_name),
       [this](const http::Response& r) {
         if (r.status == 404 && aws_error_type(r) == "ResourceNotFoundException" && channel_.arn.empty()) {
           say("DescribeSignalingChannel: no channel " + config_.channel_name + " yet, creating it");
           return create();
         }
         if (r.status != 200) return finish(false, "DescribeSignalingChannel: " + aws_error(r));
         std::string arn, status, error;
         if (!parse_describe(r.body, &arn, &status, &error)) return finish(false, "DescribeSignalingChannel: " + error);
         channel_.arn = arn;
         say("DescribeSignalingChannel: " + status + ", " + arn);
         if (status == "ACTIVE") return endpoints();
         // Just created (CREATING): ask again in a second, for up to 10 s.
         if (--describes_left_ <= 0) return finish(false, "the channel stays " + status);
         retry_timer_ = loop_.add_timer(1000, [this] {
           retry_timer_ = 0;
           describe();
         });
       });
}

void ControlPlane::create() {
  const std::string host = std::string(kService) + "." + config_.region + ".amazonaws.com";
  post(*control_, host, "/createSignalingChannel", create_body(config_.channel_name), [this](const http::Response& r) {
    if (r.status != 200) return finish(false, "CreateSignalingChannel: " + aws_error(r));
    std::string arn, error;
    if (!parse_create(r.body, &arn, &error)) return finish(false, "CreateSignalingChannel: " + error);
    channel_.arn = arn;
    say("CreateSignalingChannel: " + arn);
    describes_left_ = 10;
    describe();
  });
}

void ControlPlane::endpoints() {
  const std::string host = std::string(kService) + "." + config_.region + ".amazonaws.com";
  post(*control_, host, "/getSignalingChannelEndpoint", endpoint_body(channel_.arn), [this](const http::Response& r) {
    if (r.status != 200) return finish(false, "GetSignalingChannelEndpoint: " + aws_error(r));
    std::string error;
    if (!parse_endpoints(r.body, &channel_, &error)) return finish(false, "GetSignalingChannelEndpoint: " + error);
    say("GetSignalingChannelEndpoint: WSS " + channel_.wss_endpoint + ", HTTPS " + channel_.https_endpoint);
    channel_https_ = std::make_unique<http::HttpsClient>(
        loop_, http::HttpsConfig{host_of(channel_.https_endpoint), 443, config_.trust_roots});
    ice_servers();
  });
}

void ControlPlane::ice_servers() {
  post(*channel_https_, host_of(channel_.https_endpoint), "/v1/get-ice-server-config",
       ice_config_body(channel_.arn, config_.client_id), [this](const http::Response& r) {
         if (r.status != 200) return finish(false, "GetIceServerConfig: " + aws_error(r));
         std::string error;
         if (!parse_ice_servers(r.body, &channel_.ice_servers, &error)) return finish(false, "GetIceServerConfig: " + error);
         say("GetIceServerConfig: " + std::to_string(channel_.ice_servers.size()) + " TURN server(s)");
         finish(true, "");
       });
}

void ControlPlane::finish(bool ok, const std::string& error) {
  Done done = std::move(done_);
  done_ = nullptr;
  if (done) done(ok, channel_, error);
}

}  // namespace wr::kvs
