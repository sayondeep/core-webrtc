// https_client.h — one HTTPS request at a time, on the event loop (Step R3b).
//
// HTTPS is HTTP inside TLS: the same request and response bytes (http.h), but
// written into a tls::Session instead of the socket, and read out of it:
//
//   request()   resolve the host (DNS)              blocking (see below)
//               open a NON-BLOCKING TCP connect      the loop says when it is done
//   connected   TLS handshake: ClientHello ... the server's chain checked up
//               to one of our trust roots, its name, its dates (tls/session.h)
//   handshaken  Request::serialize() -> session.write() -> records -> socket
//   readable    socket -> session.receive() -> plaintext -> ResponseParser
//   complete    done(response) once; the connection is closed
//
// One connection per request: simple, and the KVS control-plane calls (R3c) are
// three requests once per start-up and per credential renewal. Keeping the
// connection for the next request (keep-alive) can come when something needs it.
//
// Everything runs on the loop's thread: request() and done() included. DNS
// (getaddrinfo) blocks the loop for its duration — on the signaling side that
// delays only signaling.
//
// Failure is always reported through done(), exactly once, with a reason:
// DNS, connect, TLS (which check failed), a malformed response, the server
// closing early, or the timeout. An HTTP error status (403, 500) is NOT a
// failure here: it is a response, and the caller reads it.

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"
#include "core/socket.h"
#include "core/tcp.h"
#include "http/http.h"
#include "tls/session.h"

namespace wr::http {

struct HttpsConfig {
  std::string host;                // "kinesisvideo.us-east-1.amazonaws.com": DNS name, SNI, checked name
  uint16_t port = 443;
  std::vector<Bytes> trust_roots;  // DER; at least one (aws::amazon_root_ca1() for AWS)
  int timeout_ms = 15000;          // the whole request: connect, handshake, response
};

class HttpsClient {
 public:
  // ok: a complete response arrived (any status). !ok: why not, in `error`.
  using Done = std::function<void(bool ok, const Response& response, const std::string& error)>;

  HttpsClient(EventLoop& loop, HttpsConfig config);
  ~HttpsClient();  // a request in flight is dropped; done() is not called
  HttpsClient(const HttpsClient&) = delete;
  HttpsClient& operator=(const HttpsClient&) = delete;

  // Sends `r` ("Host" is added if missing). False if a request is already in
  // flight (done() not called then). Otherwise done() follows, once, later —
  // never from inside request() itself.
  bool request(const Request& r, Done done);
  bool busy() const { return busy_; }

  // What the last TLS handshake agreed ("TLSv1.3", "TLS1-3-AES-128-GCM-SHA256").
  const tls::Peer& peer() const { return peer_; }

 private:
  void start();
  void connect_ready();
  void readable();
  void pump();  // the session's records -> the socket
  void fail(const std::string& why);
  void succeed();
  void finish(bool ok, const std::string& why);
  void teardown();

  EventLoop& loop_;
  HttpsConfig config_;
  bool busy_ = false;
  bool finishing_ = false;
  std::string request_bytes_;
  Done done_;
  int connect_fd_ = -1;
  std::optional<SocketAddr> addr_;
  std::optional<TcpConnection> tcp_;
  std::unique_ptr<tls::Session> session_;
  ResponseParser parser_;
  tls::Peer peer_;
  EventLoop::TimerId timer_ = 0;
  // Each request's callbacks carry its number: a late callback of an earlier
  // request (posted before a teardown) sees a different number and does nothing.
  std::shared_ptr<uint64_t> generation_ = std::make_shared<uint64_t>(0);
};

}  // namespace wr::http
