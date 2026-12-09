// HTTP parser tests. The key property: the result must not depend on HOW TCP
// happened to split the bytes.

#include <string>

#include "http/http.h"
#include "test.h"

using namespace wr;
using http::ParseStatus;

static ParseStatus feed(http::RequestParser& p, const std::string& s) {
  return p.feed(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

static const char* kGet =
    "GET /index.html?x=1 HTTP/1.1\r\n"
    "Host: localhost:8080\r\n"
    "User-Agent: test\r\n"
    "\r\n";

TEST(http_parses_a_complete_get) {
  http::RequestParser p;
  CHECK(feed(p, kGet) == ParseStatus::Complete);
  const http::Request& r = p.request();
  CHECK_EQ(r.method, std::string("GET"));
  CHECK_EQ(r.target, std::string("/index.html?x=1"));
  CHECK_EQ(r.path(), std::string("/index.html"));
  CHECK_EQ(r.version, std::string("HTTP/1.1"));
  CHECK_EQ(int(r.headers.size()), 2);
  CHECK(r.body.empty());
}

TEST(http_query_parameters) {
  http::Request r;
  r.target = "/ws?room=demo&role=camera&flag";
  CHECK_EQ(r.path(), std::string("/ws"));
  CHECK_EQ(r.query("room"), std::string("demo"));
  CHECK_EQ(r.query("role"), std::string("camera"));
  CHECK_EQ(r.query("flag"), std::string(""));
  CHECK_EQ(r.query("oom"), std::string(""));  // not a suffix match
  r.target = "/ws";
  CHECK_EQ(r.query("room"), std::string(""));
}

TEST(http_header_names_are_case_insensitive) {
  http::RequestParser p;
  feed(p, kGet);
  CHECK(p.request().header("host") != nullptr);
  CHECK(p.request().header("HOST") != nullptr);
  CHECK_EQ(*p.request().header("Host"), std::string("localhost:8080"));
  CHECK(p.request().header("Cookie") == nullptr);
}

TEST(http_request_arriving_one_byte_at_a_time) {
  // The worst case TCP can produce: every recv() returns a single byte.
  http::RequestParser p;
  std::string s = kGet;
  for (size_t i = 0; i + 1 < s.size(); i++) CHECK(feed(p, s.substr(i, 1)) == ParseStatus::NeedMore);
  CHECK(feed(p, s.substr(s.size() - 1)) == ParseStatus::Complete);
  CHECK_EQ(p.request().target, std::string("/index.html?x=1"));
}

TEST(http_body_uses_content_length) {
  http::RequestParser p;
  CHECK(feed(p, "POST /offer HTTP/1.1\r\nContent-Length: 5\r\n\r\nhel") == ParseStatus::NeedMore);
  CHECK(feed(p, "lo") == ParseStatus::Complete);
  CHECK_EQ(p.request().body, std::string("hello"));
}

TEST(http_two_requests_in_one_chunk) {
  // TCP may also deliver MORE than one message per recv(). The parser must stop
  // at the end of the first request and hand back the rest untouched.
  http::RequestParser p;
  std::string two = std::string(kGet) + "GET /second HTTP/1.1\r\n\r\n";
  CHECK(feed(p, two) == ParseStatus::Complete);
  CHECK_EQ(p.request().path(), std::string("/index.html"));

  std::string rest = p.take_leftover();
  CHECK_EQ(rest, std::string("GET /second HTTP/1.1\r\n\r\n"));
  p.reset();
  CHECK(feed(p, rest) == ParseStatus::Complete);
  CHECK_EQ(p.request().path(), std::string("/second"));
}

TEST(http_rejects_malformed_requests) {
  const char* bad[] = {
      "GARBAGE\r\n\r\n",                                 // no spaces in the request line
      "GET index.html HTTP/1.1\r\n\r\n",                 // target must start with '/'
      "GET / SPDY/3\r\n\r\n",                            // not HTTP/1.x
      "GET / HTTP/1.1\r\nNoColonHere\r\n\r\n",           // header without ':'
      "POST / HTTP/1.1\r\nContent-Length: -5\r\n\r\n",   // negative length
      "POST / HTTP/1.1\r\nContent-Length: 12abc\r\n\r\n",
  };
  for (const char* b : bad) {
    http::RequestParser p;
    CHECK(feed(p, b) == ParseStatus::Error);
  }
}

TEST(http_rejects_oversized_headers_and_bodies) {
  http::RequestParser p;
  std::string huge = "GET / HTTP/1.1\r\nX: " + std::string(http::RequestParser::kMaxHeaderBytes, 'a');
  CHECK(feed(p, huge) == ParseStatus::Error);  // never ends, never accepted

  http::RequestParser q;
  CHECK(feed(q, "POST / HTTP/1.1\r\nContent-Length: 99999999\r\n\r\n") == ParseStatus::Error);
}

TEST(http_response_serialization) {
  http::Response r = http::text_response(404, "Not Found", "nope\n");
  CHECK_EQ(r.serialize(), std::string("HTTP/1.1 404 Not Found\r\n"
                                      "Content-Type: text/plain; charset=utf-8\r\n"
                                      "Content-Length: 5\r\n"
                                      "\r\n"
                                      "nope\n"));

  http::Response upgrade;  // 101 has no body and no Content-Length (used in Step 11)
  upgrade.status = 101;
  upgrade.reason = "Switching Protocols";
  CHECK_EQ(upgrade.serialize(), std::string("HTTP/1.1 101 Switching Protocols\r\n\r\n"));
}

// ---- Step R3a: the client side ---------------------------------------------

static ParseStatus feed(http::ResponseParser& p, const std::string& s) {
  return p.feed(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

// The KVS signaling service's real answer to an unsigned call (curl, 2026-12-09).
static const char* kAwsForbidden =
    "HTTP/1.1 403 Forbidden\r\n"
    "Date: Wed, 09 Dec 2026 10:25:40 GMT\r\n"
    "Content-Type: application/json\r\n"
    "Content-Length: 42\r\n"
    "Connection: keep-alive\r\n"
    "x-amzn-RequestId: 1816bed4-8844-4f1c-bbb4-a01238caa844\r\n"
    "x-amzn-ErrorType: MissingAuthenticationTokenException:http://internal.amazon.com/coral/"
    "com.amazon.coral.service/\r\n"
    "\r\n"
    "{\"message\":\"Missing Authentication Token\"}";

TEST(http_request_serialization) {
  http::Request r;
  r.method = "POST";
  r.target = "/describeSignalingChannel";
  r.headers = {{"Host", "kinesisvideo.us-east-1.amazonaws.com"}, {"Content-Type", "application/json"}};
  r.body = "{\"ChannelName\":\"esp-v1-x\"}";
  CHECK_EQ(r.serialize(), std::string("POST /describeSignalingChannel HTTP/1.1\r\n"
                                      "Host: kinesisvideo.us-east-1.amazonaws.com\r\n"
                                      "Content-Type: application/json\r\n"
                                      "Content-Length: 26\r\n"
                                      "\r\n"
                                      "{\"ChannelName\":\"esp-v1-x\"}"));
  // A GET without a body has no length; an empty POST says 0.
  http::Request get;
  get.method = "GET";
  get.target = "/";
  CHECK_EQ(get.serialize(), std::string("GET / HTTP/1.1\r\n\r\n"));
  http::Request empty_post;
  empty_post.method = "POST";
  empty_post.target = "/";
  CHECK_EQ(empty_post.serialize(), std::string("POST / HTTP/1.1\r\nContent-Length: 0\r\n\r\n"));
  // What the server parses is what we meant.
  http::RequestParser p;
  const std::string bytes = r.serialize();
  CHECK(p.feed(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()) == ParseStatus::Complete);
  CHECK_EQ(p.request().body, r.body);
}

TEST(http_response_from_aws_with_content_length) {
  http::ResponseParser p;
  CHECK(feed(p, kAwsForbidden) == ParseStatus::Complete);
  const http::Response& r = p.response();
  CHECK_EQ(r.status, 403);
  CHECK_EQ(r.reason, std::string("Forbidden"));
  CHECK_EQ(*r.header("x-amzn-errortype"),
           std::string("MissingAuthenticationTokenException:http://internal.amazon.com/coral/"
                       "com.amazon.coral.service/"));
  CHECK_EQ(r.body, std::string("{\"message\":\"Missing Authentication Token\"}"));
}

TEST(http_response_arriving_one_byte_at_a_time) {
  http::ResponseParser p;
  const std::string s = kAwsForbidden;
  for (size_t i = 0; i + 1 < s.size(); i++) CHECK(feed(p, s.substr(i, 1)) == ParseStatus::NeedMore);
  CHECK(feed(p, s.substr(s.size() - 1)) == ParseStatus::Complete);
  CHECK_EQ(p.response().body.size(), size_t(42));
}

// Chunked: "1a" = 26 bytes, an extension after ';', a trailer line, split mid-size and mid-data.
TEST(http_response_chunked) {
  const std::string s =
      "HTTP/1.1 200 OK\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "1a;name=value\r\n"
      "abcdefghijklmnopqrstuvwxyz\r\n"
      "A\r\n"
      "0123456789\r\n"
      "0\r\n"
      "X-Trailer: ignored\r\n"
      "\r\n"
      "HTTP/1.1 200 OK";  // the next response on the connection
  for (size_t cut : {size_t(40), size_t(50), size_t(62), size_t(75), s.size()}) {
    http::ResponseParser p;
    ParseStatus st = feed(p, s.substr(0, cut));
    if (st == ParseStatus::NeedMore) st = feed(p, s.substr(cut));
    CHECK(st == ParseStatus::Complete);
    CHECK_EQ(p.response().body, std::string("abcdefghijklmnopqrstuvwxyz0123456789"));
    CHECK_EQ(p.take_leftover(), std::string("HTTP/1.1 200 OK"));
  }
}

// 101: complete at the end of the head; what follows is the new protocol (R4: WebSocket frames).
TEST(http_response_101_hands_over_the_rest) {
  http::ResponseParser p;
  CHECK(feed(p, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n\x81\x02hi") ==
        ParseStatus::Complete);
  CHECK_EQ(p.response().status, 101);
  CHECK(p.response().body.empty());
  CHECK_EQ(p.take_leftover(), std::string("\x81\x02hi"));

  http::ResponseParser q;  // 204 and 304 have no body either, whatever follows
  CHECK(feed(q, "HTTP/1.1 204 No Content\r\n\r\n") == ParseStatus::Complete);
}

TEST(http_response_until_the_connection_closes) {
  http::ResponseParser p;
  CHECK(feed(p, "HTTP/1.0 200 OK\r\n\r\npart one, ") == ParseStatus::NeedMore);
  CHECK(feed(p, "part two") == ParseStatus::NeedMore);
  CHECK(p.finish() == ParseStatus::Complete);
  CHECK_EQ(p.response().body, std::string("part one, part two"));
  CHECK_EQ(p.response().reason, std::string("OK"));

  // Cut short: a Content-Length body, or the head itself.
  http::ResponseParser q;
  CHECK(feed(q, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort") == ParseStatus::NeedMore);
  CHECK(q.finish() == ParseStatus::Error);
  http::ResponseParser r;
  CHECK(feed(r, "HTTP/1.1 200 OK\r\nContent-") == ParseStatus::NeedMore);
  CHECK(r.finish() == ParseStatus::Error);
}

TEST(http_response_rejects_what_it_cannot_trust) {
  const char* bad[] = {
      "HTTP/2 200 OK\r\n\r\n",                                       // not HTTP/1.x
      "HTTP/1.1 2x0 OK\r\n\r\n",                                     // status not 3 digits
      "HTTP/1.1 200OK\r\n\r\n",                                      // no space after the status
      "HTTP/1.1 200 OK\r\nno colon here\r\n\r\n",                    // a header without ':'
      "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n",               // a length that is not digits
      "HTTP/1.1 200 OK\r\nContent-Length: 99999999999\r\n\r\n",      // absurdly long
      "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n",          // a coding we never asked for
      "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", // a chunk size that is not hex
      "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcXY",  // data not followed by CRLF
  };
  for (const char* s : bad) {
    http::ResponseParser p;
    CHECK(feed(p, s) == ParseStatus::Error);
  }
  http::ResponseParser big;  // headers that never end
  CHECK(feed(big, "HTTP/1.1 200 OK\r\nX: " + std::string(http::ResponseParser::kMaxHeaderBytes, 'a')) ==
        ParseStatus::Error);
}
