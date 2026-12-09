// https_client.cpp — one HTTPS request at a time (Step R3b). See https_client.h.

#include "http/https_client.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace wr::http {

HttpsClient::HttpsClient(EventLoop& loop, HttpsConfig config) : loop_(loop), config_(std::move(config)) {}

HttpsClient::~HttpsClient() {
  ++*generation_;  // posted callbacks of ours become no-ops
  teardown();
}

bool HttpsClient::request(const Request& r, Done done) {
  if (busy_) return false;
  Request req = r;
  if (!req.header("Host")) {
    req.headers.insert(req.headers.begin(),
                       {"Host", config_.port == 443 ? config_.host : config_.host + ":" + std::to_string(config_.port)});
  }
  request_bytes_ = req.serialize();
  done_ = std::move(done);
  busy_ = true;
  finishing_ = false;
  parser_.reset();
  peer_ = {};
  // Start on the next loop turn: done() must never run inside request().
  const uint64_t gen = ++*generation_;
  std::weak_ptr<uint64_t> alive = generation_;
  loop_.post([this, gen, alive] {
    auto g = alive.lock();
    if (g && *g == gen) start();
  });
  return true;
}

void HttpsClient::start() {
  timer_ = loop_.add_timer(config_.timeout_ms, [this] {
    timer_ = 0;
    fail("no answer within " + std::to_string(config_.timeout_ms) + " ms");
  });
  addr_ = SocketAddr::resolve(config_.host, config_.port);
  if (!addr_) return fail("cannot resolve " + config_.host);
  const int fd = ::socket(addr_->family(), SOCK_STREAM, 0);
  if (fd < 0) return fail(std::string("socket: ") + std::strerror(errno));
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  if (::connect(fd, addr_->raw(), addr_->raw_len()) < 0 && errno != EINPROGRESS) {
    const std::string why = std::string("connect: ") + std::strerror(errno);
    ::close(fd);
    return fail(why);
  }
  connect_fd_ = fd;
  // Success shows as writable, a refusal as POLLHUP (handed to READABLE watchers): watch both.
  loop_.watch_writable(fd, [this] { connect_ready(); });
  loop_.watch_readable(fd, [this] { connect_ready(); });
}

void HttpsClient::connect_ready() {
  const int fd = connect_fd_;
  if (fd < 0) return;
  loop_.unwatch(fd);
  connect_fd_ = -1;
  int err = 0;
  socklen_t len = sizeof err;
  ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
  if (err != 0) {
    ::close(fd);
    return fail("connect to " + config_.host + ": " + std::strerror(err));
  }
  tcp_.emplace(fd, *addr_);
  loop_.watch_readable(fd, [this] { readable(); });

  // TCP is up: the TLS handshake. The request waits inside the session until
  // the handshake is done (Session::write before connected queues it).
  tls::Config tc;
  tc.role = tls::Role::client;
  tc.server_name = config_.host;
  tc.trust_roots = config_.trust_roots;
  tc.min_version = tls::Version::tls1_2;  // AWS speaks 1.3; some endpoints may still be 1.2
  tc.max_version = tls::Version::tls1_3;
  tls::Session::Events ev;
  ev.on_connected = [this](const tls::Peer& p) { peer_ = p; };
  ev.on_data = [this](const uint8_t* d, size_t n) {
    if (finishing_) return;
    const ParseStatus st = parser_.feed(d, n);
    if (st == ParseStatus::Error) return fail("malformed HTTP response");
    if (st == ParseStatus::Complete) succeed();
  };
  ev.on_failed = [this](tls::Failure f, const std::string& why) {
    fail(std::string("TLS ") + tls::failure_name(f) + ": " + why);
  };
  ev.on_closed = [this] {  // the server's close_notify: a body "until close" ends here
    if (finishing_) return;
    if (parser_.finish() == ParseStatus::Complete) return succeed();
    fail("the server closed before the response was complete");
  };
  session_ = std::make_unique<tls::Session>(std::move(tc), std::move(ev));
  std::string error;
  if (!session_->start(&error)) return fail("TLS: " + error);
  session_->write(reinterpret_cast<const uint8_t*>(request_bytes_.data()), request_bytes_.size());
  pump();
}

void HttpsClient::readable() {
  if (!tcp_ || !session_) return;
  uint8_t buf[4096];
  for (;;) {
    const long n = tcp_->recv(buf, sizeof buf);
    if (n == TcpConnection::kWouldBlock) break;
    if (n == TcpConnection::kClosed || n < 0) {
      // TCP ended without close_notify. A body "until close" is still complete
      // (servers do this); anything else was cut short.
      if (finishing_) return;
      if (parser_.finish() == ParseStatus::Complete) return succeed();
      return fail(n == TcpConnection::kClosed ? "the server closed the connection" : "the connection broke");
    }
    session_->receive(buf, size_t(n));
    if (finishing_) return;  // the response is complete (or failed): teardown is posted
  }
  pump();
}

void HttpsClient::pump() {
  if (!tcp_ || !session_) return;
  if (session_->has_output()) {
    const Bytes out = session_->take_output();
    if (!tcp_->send(out.data(), out.size())) return fail("the connection broke while sending");
  }
  if (tcp_->has_pending()) {
    loop_.watch_writable(tcp_->fd(), [this] {
      if (!tcp_) return;
      if (!tcp_->flush()) return fail("the connection broke while sending");
      if (!tcp_->has_pending()) loop_.unwatch_writable(tcp_->fd());
    });
  }
}

void HttpsClient::succeed() { finish(true, ""); }
void HttpsClient::fail(const std::string& why) { finish(false, why); }

// Called from inside the session's or the socket's callbacks: the session and
// socket may be on the call stack, so they are torn down on the next loop turn,
// and done() is called after that — once.
void HttpsClient::finish(bool ok, const std::string& why) {
  if (finishing_ || !busy_) return;
  finishing_ = true;
  const uint64_t gen = *generation_;
  std::weak_ptr<uint64_t> alive = generation_;
  loop_.post([this, gen, alive, ok, why] {
    auto g = alive.lock();
    if (!g || *g != gen) return;
    if (session_ && ok) {  // a polite end: close_notify, best effort
      session_->close();
      if (tcp_ && session_->has_output()) {
        const Bytes out = session_->take_output();
        tcp_->send(out.data(), out.size());
      }
    }
    teardown();
    busy_ = false;
    Done done = std::move(done_);
    done_ = nullptr;
    const Response response = parser_.response();
    if (done) done(ok, response, why);  // last: done() may start the next request
  });
}

void HttpsClient::teardown() {
  if (timer_) {
    loop_.cancel_timer(timer_);
    timer_ = 0;
  }
  if (connect_fd_ >= 0) {
    loop_.unwatch(connect_fd_);
    ::close(connect_fd_);
    connect_fd_ = -1;
  }
  if (tcp_) {
    loop_.unwatch(tcp_->fd());
    tcp_.reset();  // closes the socket
  }
  session_.reset();
}

}  // namespace wr::http
