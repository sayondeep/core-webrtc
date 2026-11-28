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
