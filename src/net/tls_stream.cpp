// tls_stream.cpp — a TLS connection that stays open (Step R4b). See tls_stream.h.

#include "net/tls_stream.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace wr::net {

TlsStream::TlsStream(EventLoop& loop, Config config, Events events)
    : loop_(loop), config_(std::move(config)), ev_(std::move(events)) {}

TlsStream::~TlsStream() {
  ++*generation_;
  teardown();
}

void TlsStream::open() {
  const uint64_t gen = *generation_;
  std::weak_ptr<uint64_t> alive = generation_;
  loop_.post([this, gen, alive] {
    auto g = alive.lock();
    if (g && *g == gen && !closing_) start();
  });
}

void TlsStream::start() {
  timer_ = loop_.add_timer(config_.connect_timeout_ms, [this] {
    timer_ = 0;
    shutdown("no connection within " + std::to_string(config_.connect_timeout_ms) + " ms");
  });
  addr_ = SocketAddr::resolve(config_.host, config_.port);
  if (!addr_) return shutdown("cannot resolve " + config_.host);
  const int fd = ::socket(addr_->family(), SOCK_STREAM, 0);
  if (fd < 0) return shutdown(std::string("socket: ") + std::strerror(errno));
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  if (::connect(fd, addr_->raw(), addr_->raw_len()) < 0 && errno != EINPROGRESS) {
    const std::string why = std::string("connect: ") + std::strerror(errno);
    ::close(fd);
    return shutdown(why);
  }
  connect_fd_ = fd;
  // Success shows as writable, a refusal as POLLHUP (handed to READABLE watchers): watch both.
  loop_.watch_writable(fd, [this] { connect_ready(); });
  loop_.watch_readable(fd, [this] { connect_ready(); });
}

void TlsStream::connect_ready() {
  const int fd = connect_fd_;
  if (fd < 0 || closing_) return;
  loop_.unwatch(fd);
  connect_fd_ = -1;
  int err = 0;
  socklen_t len = sizeof err;
  ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
  if (err != 0) {
    ::close(fd);
    return shutdown("connect to " + config_.host + ": " + std::strerror(err));
  }
  tcp_.emplace(fd, *addr_);
  loop_.watch_readable(fd, [this] { readable(); });

  tls::Config tc;
  tc.role = tls::Role::client;
  tc.server_name = config_.host;
  tc.trust_roots = config_.trust_roots;
  tc.min_version = tls::Version::tls1_2;
  tc.max_version = tls::Version::tls1_3;
  // The session calls these from inside its receive(). They only take notes;
  // after_receive() acts on them once receive() has returned.
  tls::Session::Events ev;
  ev.on_connected = [this](const tls::Peer& p) { peer_ = p; };
  ev.on_data = [this](const uint8_t* d, size_t n) { rx_.insert(rx_.end(), d, d + n); };
  ev.on_failed = [this](tls::Failure f, const std::string& why) {
    failed_ = true;
    fail_why_ = std::string("TLS ") + tls::failure_name(f) + ": " + why;
  };
  ev.on_closed = [this] { peer_closed_ = true; };
  session_ = std::make_unique<tls::Session>(std::move(tc), std::move(ev));
  std::string error;
  if (!session_->start(&error)) return shutdown("TLS: " + error);
  pump();  // the ClientHello
}

void TlsStream::readable() {
  if (!tcp_ || !session_ || closing_) return;
  uint8_t buf[4096];
  for (;;) {
    const long n = tcp_->recv(buf, sizeof buf);
    if (n == TcpConnection::kWouldBlock) break;
    if (n == TcpConnection::kClosed) return shutdown("the server closed the connection");
    if (n < 0) return shutdown("the connection broke");
    session_->receive(buf, size_t(n));
    if (!after_receive()) return;
  }
}

// What the session noted during receive(), handled now that it has returned.
// False: the stream is ending (or the user closed it from a callback).
bool TlsStream::after_receive() {
  if (failed_) {
    shutdown(fail_why_);
    return false;
  }
  if (session_->connected() && !open_reported_) {
    open_reported_ = true;
    if (timer_) {
      loop_.cancel_timer(timer_);
      timer_ = 0;
    }
    if (ev_.on_open) ev_.on_open(peer_);
    if (closing_) return false;
  }
  if (!rx_.empty()) {
    Bytes data;
    data.swap(rx_);
    if (ev_.on_data) ev_.on_data(data.data(), data.size());
    if (closing_) return false;
  }
  if (peer_closed_) {  // close_notify
    shutdown("the server closed the connection");
    return false;
  }
  pump();  // handshake records, or what the callbacks wrote
  return !closing_;
}

bool TlsStream::write(const uint8_t* data, size_t size) {
  if (!open_reported_ || closing_ || !session_) return false;
  if (!session_->write(data, size)) return false;
  pump();
  return !closing_;
}

void TlsStream::pump() {
  if (!tcp_ || !session_) return;
  if (session_->has_output()) {
    const Bytes out = session_->take_output();
    if (!tcp_->send(out.data(), out.size())) return shutdown("the connection broke while sending");
  }
  // The kernel took only part (lwIP's send buffer is a few kB): the rest goes
  // when the socket is writable again.
  if (tcp_->has_pending()) {
    loop_.watch_writable(tcp_->fd(), [this] {
      if (!tcp_) return;
      if (!tcp_->flush()) return shutdown("the connection broke while sending");
      if (!tcp_->has_pending()) loop_.unwatch_writable(tcp_->fd());
    });
  }
}

void TlsStream::shutdown(const std::string& why) {
  if (closing_) return;
  closing_ = true;
  const uint64_t gen = *generation_;
  std::weak_ptr<uint64_t> alive = generation_;
  loop_.post([this, gen, alive, why] {
    auto g = alive.lock();
    if (!g || *g != gen) return;
    teardown();
    if (ev_.on_closed) ev_.on_closed(why);  // last: the owner may destroy us here
  });
}

void TlsStream::close() {
  if (closing_) return;
  closing_ = true;
  if (session_ && session_->connected() && tcp_) {  // a polite end, best effort
    session_->close();
    if (session_->has_output()) {
      const Bytes out = session_->take_output();
      tcp_->send(out.data(), out.size());
    }
  }
  const uint64_t gen = *generation_;
  std::weak_ptr<uint64_t> alive = generation_;
  loop_.post([this, gen, alive] {
    auto g = alive.lock();
    if (g && *g == gen) teardown();
  });
}

void TlsStream::teardown() {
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
    tcp_.reset();
  }
  session_.reset();
}

}  // namespace wr::net
