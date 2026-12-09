// The KVS signaling service's control plane (Step R3c): bodies, answers, errors.
// The network calls themselves run on the camera (they need its AWS credentials).
//
// Answers are shaped as the KVS API reference shows them (DescribeSignalingChannel,
// GetSignalingChannelEndpoint, GetIceServerConfig); the 403 is the real one
// AWS sent to our unsigned request in R3a/R3b.

#include <string>

#include "kvs/control_plane.h"
#include "test.h"

using namespace wr;
using namespace wr::kvs;

TEST(kvs_request_bodies) {
  CHECK_EQ(describe_body("esp-v1-WkPRvSFh3X8S48f3cty9oU"),
           std::string("{\"ChannelName\":\"esp-v1-WkPRvSFh3X8S48f3cty9oU\"}"));
  CHECK_EQ(create_body("cam"), std::string("{\"ChannelName\":\"cam\",\"ChannelType\":\"SINGLE_MASTER\","
                                           "\"SingleMasterConfiguration\":{\"MessageTtlSeconds\":60}}"));
  const std::string arn = "arn:aws:kinesisvideo:us-east-1:123456789012:channel/cam/1700000000000";
  CHECK_EQ(endpoint_body(arn),
           "{\"ChannelARN\":\"" + arn +
               "\",\"SingleMasterChannelEndpointConfiguration\":{\"Protocols\":[\"WSS\",\"HTTPS\"],\"Role\":\"MASTER\"}}");
  CHECK_EQ(ice_config_body(arn, "ProducerMaster"),
           "{\"ChannelARN\":\"" + arn + "\",\"ClientId\":\"ProducerMaster\",\"Service\":\"TURN\"}");
  // A name is quoted as JSON, whatever it contains.
  CHECK_EQ(describe_body("a\"b"), std::string("{\"ChannelName\":\"a\\\"b\"}"));
}

TEST(kvs_parses_describe_and_create) {
  std::string arn, status, error;
  CHECK(parse_describe("{\"ChannelInfo\":{\"ChannelARN\":\"arn:aws:kinesisvideo:us-east-1:1:channel/cam/2\","
                       "\"ChannelName\":\"cam\",\"ChannelStatus\":\"ACTIVE\",\"ChannelType\":\"SINGLE_MASTER\","
                       "\"CreationTime\":1.7E9,\"SingleMasterConfiguration\":{\"MessageTtlSeconds\":60},"
                       "\"Version\":\"abc\"}}",
                       &arn, &status, &error));
  CHECK_EQ(arn, std::string("arn:aws:kinesisvideo:us-east-1:1:channel/cam/2"));
  CHECK_EQ(status, std::string("ACTIVE"));
  CHECK(!parse_describe("{\"ChannelInfo\":{}}", &arn, &status, &error));
  CHECK(!parse_describe("not json", &arn, &status, &error));

  CHECK(parse_create("{\"ChannelARN\":\"arn:x\"}", &arn, &error));
  CHECK_EQ(arn, std::string("arn:x"));
}

TEST(kvs_parses_endpoints) {
  Channel c;
  std::string error;
  CHECK(parse_endpoints("{\"ResourceEndpointList\":["
                        "{\"Protocol\":\"WSS\",\"ResourceEndpoint\":\"wss://m-26d02974.kinesisvideo.us-east-1.amazonaws.com\"},"
                        "{\"Protocol\":\"HTTPS\",\"ResourceEndpoint\":\"https://r-2c136a55.kinesisvideo.us-east-1.amazonaws.com\"}]}",
                        &c, &error));
  CHECK_EQ(c.wss_endpoint, std::string("wss://m-26d02974.kinesisvideo.us-east-1.amazonaws.com"));
  CHECK_EQ(c.https_endpoint, std::string("https://r-2c136a55.kinesisvideo.us-east-1.amazonaws.com"));
  CHECK_EQ(host_of(c.https_endpoint), std::string("r-2c136a55.kinesisvideo.us-east-1.amazonaws.com"));
  CHECK_EQ(host_of("wss://m-1.example.com:443/path"), std::string("m-1.example.com"));

  Channel only_wss;
  CHECK(!parse_endpoints("{\"ResourceEndpointList\":[{\"Protocol\":\"WSS\",\"ResourceEndpoint\":\"wss://m\"}]}",
                         &only_wss, &error));
}

TEST(kvs_parses_ice_servers) {
  std::vector<IceServer> servers;
  std::string error;
  CHECK(parse_ice_servers("{\"IceServerList\":[{\"Password\":\"p1\",\"Ttl\":300,"
                          "\"Uris\":[\"turn:1-2-3-4.t-1.kinesisvideo.us-east-1.amazonaws.com:443?transport=udp\","
                          "\"turns:1-2-3-4.t-1.kinesisvideo.us-east-1.amazonaws.com:443?transport=udp\","
                          "\"turns:1-2-3-4.t-1.kinesisvideo.us-east-1.amazonaws.com:443?transport=tcp\"],"
                          "\"Username\":\"1700000300:djE6...\"},"
                          "{\"Password\":\"p2\",\"Ttl\":300,\"Uris\":[\"turn:5-6-7-8.t-1.kinesisvideo.us-east-1.amazonaws.com:443?transport=udp\"],"
                          "\"Username\":\"u2\"}]}",
                          &servers, &error));
  CHECK_EQ(servers.size(), size_t(2));
  CHECK_EQ(servers[0].uris.size(), size_t(3));
  CHECK_EQ(servers[0].ttl_seconds, 300);
  CHECK_EQ(servers[0].password, std::string("p1"));
  CHECK_EQ(servers[1].username, std::string("u2"));
  CHECK(parse_ice_servers("{\"IceServerList\":[]}", &servers, &error));  // no TURN: valid
  CHECK(servers.empty());
  CHECK(!parse_ice_servers("{}", &servers, &error));
}

TEST(kvs_aws_errors) {
  http::Response forbidden;  // the real answer to an unsigned request (R3a)
  forbidden.status = 403;
  forbidden.headers = {{"x-amzn-ErrorType", "MissingAuthenticationTokenException:http://internal.amazon.com/coral/"
                                            "com.amazon.coral.service/"}};
  forbidden.body = "{\"message\":\"Missing Authentication Token\"}";
  CHECK_EQ(aws_error_type(forbidden), std::string("MissingAuthenticationTokenException"));
  CHECK_EQ(aws_error(forbidden), std::string("403 MissingAuthenticationTokenException: Missing Authentication Token"));

  http::Response missing;  // the error name only in the body
  missing.status = 404;
  missing.body = "{\"__type\":\"com.amazon#ResourceNotFoundException\",\"Message\":\"The requested channel is not found\"}";
  CHECK_EQ(aws_error_type(missing), std::string("ResourceNotFoundException"));
  CHECK_EQ(aws_error(missing), std::string("404 ResourceNotFoundException: The requested channel is not found"));
}

// What goes on the wire: the body as given, and every header signed.
TEST(kvs_signed_post) {
  const aws::Credentials creds{"AKIDEXAMPLE", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "token"};
  const http::Request r = signed_post("kinesisvideo.us-east-1.amazonaws.com", "/describeSignalingChannel",
                                      describe_body("cam"), creds, "us-east-1", 1440938160);
  CHECK_EQ(r.method, std::string("POST"));
  CHECK_EQ(r.target, std::string("/describeSignalingChannel"));
  CHECK_EQ(r.body, describe_body("cam"));
  CHECK_EQ(*r.header("X-Amz-Date"), std::string("20150830T123600Z"));
  CHECK_EQ(*r.header("X-Amz-Security-Token"), std::string("token"));
  const std::string auth = *r.header("Authorization");
  CHECK(auth.find("Credential=AKIDEXAMPLE/20150830/us-east-1/kinesisvideo/aws4_request") != std::string::npos);
  CHECK(auth.find("SignedHeaders=content-type;host;x-amz-date;x-amz-security-token") != std::string::npos);
}
