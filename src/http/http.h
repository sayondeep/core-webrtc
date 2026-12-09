// http.h — a minimal HTTP/1.1 server-side codec (RFC 9112), Step 10.
//
// An HTTP request is plain text over TCP:
//
//   GET /index.html HTTP/1.1\r\n          <- request line: method, target, version
//   Host: 192.168.0.137:8080\r\n          <- headers, one per line: "Name: value"
//   User-Agent: Mozilla/5.0 ...\r\n
//   \r\n                                   <- EMPTY LINE = end of headers
//   [body, exactly Content-Length bytes]  <- only if a Content-Length header says so
//
// and the response has the same shape:
//
//   HTTP/1.1 200 OK\r\n                    <- status line
//   Content-Type: text/html\r\n
//   Content-Length: 1234\r\n
//   \r\n
//   <1234 bytes of body>
//
// FRAMING — how the receiver finds the end of a message in TCP's byte stream:
//   headers end at the first "\r\n\r\n"; the body is exactly Content-Length bytes.
// Because TCP has no message boundaries, the parser is INCREMENTAL: feed it
// whatever recv() returned, and it answers NeedMore / Complete / Error.
//
// Why we need HTTP at all: it serves the test page to the browser, and the
// WebSocket connection of Step 11 starts life as an HTTP request ("Upgrade").
//
// Step R3a — the CLIENT side, for the camera's calls to AWS (the KVS signaling
// service's HTTPS API, then its WebSocket upgrade in R4): Request::serialize()
// writes a request, ResponseParser reads the answer. A response has more ways
// to say where its body ends than a request (RFC 9112 §6.3), in this order:
//
//   1. no body at all      1xx (e.g. 101 Switching Protocols: what follows is
//                          the new protocol's bytes), 204 No Content, 304
//   2. chunked             "Transfer-Encoding: chunked": the body comes in
//                          pieces, each "<size in hex>\r\n<bytes>\r\n", ended
//                          by a piece of size 0 (and optional trailer lines).
//                          The server need not know the length in advance.
//   3. Content-Length      exactly that many bytes, as for requests
//   4. until the close     none of the above: the body ends when the server
//                          closes the connection (finish())
//
// (A response to HEAD has no body whatever its headers say; we never send HEAD.)

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wr::http {

struct Request {
  std::string method;   // "GET"
  std::string target;   // "/index.html?x=1"
  std::string version;  // "HTTP/1.1"
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;

  // Header names are case-insensitive (RFC 9110 §5.1): "Host" == "host".
  // Returns nullptr if the header is absent.
  const std::string* header(const std::string& name) const;

  // The target without the "?query" part.
  std::string path() const;

  // One parameter of the query string: for "/ws?room=demo&x=1", query("room")
  // is "demo". Empty string if absent. (No %-decoding: we only use plain names.)
  std::string query(const std::string& name) const;

  // Step R3a, client side: the request as bytes ("HTTP/1.1" if version is
  // empty). Adds "Content-Length" when there is a body, or for POST/PUT
  // (an empty POST says "Content-Length: 0"), unless the headers have one.
  std::string serialize() const;
};

enum class ParseStatus { NeedMore, Complete, Error };

class RequestParser {
 public:
  // Limits protect a small device from a client that never stops sending.
  static constexpr size_t kMaxHeaderBytes = 8 * 1024;
  static constexpr size_t kMaxBodyBytes = 1024 * 1024;

  // Feed bytes exactly as recv() delivered them — any fragment size.
  ParseStatus feed(const uint8_t* data, size_t len);

  // Valid once feed() returned Complete.
  const Request& request() const { return req_; }

  // Bytes that arrived AFTER the end of this request: the start of the next
  // request, or (after a WebSocket upgrade) the first WebSocket frames.
  std::string take_leftover();

  void reset();  // ready for the next request on the same connection

 private:
  bool parse_head(const std::string& head);

  std::string buf_;
  Request req_;
  bool head_done_ = false;
  size_t body_len_ = 0;
  ParseStatus status_ = ParseStatus::NeedMore;
};

struct Response {
  int status = 200;
  std::string reason = "OK";
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;

  // Adds Content-Length automatically (unless the status forbids a body, e.g. 101).
  std::string serialize() const;

  // Step R3a: case-insensitive, nullptr if absent (as Request::header).
  const std::string* header(const std::string& name) const;
};

// Step R3a — reads a response the way RequestParser reads a request:
// incremental, any fragment size, Complete / NeedMore / Error.
class ResponseParser {
 public:
  static constexpr size_t kMaxHeaderBytes = 16 * 1024;  // AWS adds many x-amz-* headers
  static constexpr size_t kMaxBodyBytes = 1024 * 1024;

  ParseStatus feed(const uint8_t* data, size_t len);
  // The connection closed. Complete for a body that runs until the close
  // (rule 4); Error if the response was cut short.
  ParseStatus finish();

  const Response& response() const { return res_; }
  // After Complete: bytes that followed the response. After a 101, the first
  // bytes of the new protocol (WebSocket frames, R4).
  std::string take_leftover();
  void reset();

 private:
  enum class Body { none, chunked, length, until_close };
  enum class Chunk { size_line, data, data_end, trailers };
  bool parse_head(const std::string& head);
  ParseStatus parse_chunks();

  std::string buf_;
  Response res_;
  bool head_done_ = false;
  Body body_ = Body::none;
  size_t body_len_ = 0;   // Body::length
  Chunk chunk_ = Chunk::size_line;
  size_t chunk_left_ = 0;  // bytes of the current chunk still to come
  ParseStatus status_ = ParseStatus::NeedMore;
};

Response text_response(int status, const std::string& reason, const std::string& text);

const char* mime_type(const std::string& path);  // by file extension

// Serve a file from `root` for a URL path ("/" -> "/index.html").
// 400 for paths containing "..", 404 if the file doesn't exist.
Response file_response(const std::string& root, const std::string& url_path);

}  // namespace wr::http
