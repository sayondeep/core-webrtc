// socket_driver.cpp — Step C1.20a: an Uploader on a socket and an EventLoop. See socket_driver.h.

#include "upload/socket_driver.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace wr::upload {

SocketDriver::SocketDriver(EventLoop& loop, Uploader& uploader) : loop_(loop), up_(uploader) {
  // The uploader has no clock: give it the time before anything is handed to it (its first
  // upload sets the connect deadline from it).
  up_.set_time(EventLoop::now_ms());
}

SocketDriver::~SocketDriver() {
  if (timer_) loop_.cancel_timer(timer_);
  if (rate_timer_) loop_.cancel_timer(rate_timer_);
  abort_connect();
  if (tcp_) {
    loop_.unwatch(tcp_->fd());
    tcp_.reset();
  }
}

void SocketDriver::poke() {
  if (in_poke_) return;  // a callback inside: the outer poke finishes the job
  in_poke_ = true;
  up_.tick(EventLoop::now_ms());
  if (connect_fd_ >= 0 && up_.state() != State::connecting) abort_connect();  // timed out, or failed
  if (tcp_ && up_.wants_close()) {
    flush();  // a TLS alert, a GOAWAY: let them go first
    close_socket("closed by the uploader");
  }
  if (up_.wants_connection() && !socket_open()) start_connect();
  flush();
  schedule();
  in_poke_ = false;
}

void SocketDriver::start_connect() {
  const Endpoint& ep = up_.endpoint();
  addr_ = SocketAddr::resolve(ep.host, ep.port);
  if (!addr_) return up_.tcp_failed("cannot resolve " + ep.host);
  const int fd = ::socket(addr_->family(), SOCK_STREAM, 0);
  if (fd < 0) return up_.tcp_failed(std::string("socket: ") + std::strerror(errno));
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  if (::connect(fd, addr_->raw(), addr_->raw_len()) < 0 && errno != EINPROGRESS) {
    const std::string why = std::string("connect: ") + std::strerror(errno);
    ::close(fd);
    return up_.tcp_failed(why);
  }
  connect_fd_ = fd;
  // The three-way handshake ended, one way or the other (SO_ERROR says which). Success shows
  // as writable; a refusal as POLLHUP — which the loop hands to READABLE watchers only. Watch both.
  loop_.watch_writable(fd, [this] { connect_ready(); });
  loop_.watch_readable(fd, [this] { connect_ready(); });
}

void SocketDriver::connect_ready() {
  const int fd = connect_fd_;
  if (fd < 0) return;
  loop_.unwatch(fd);
  connect_fd_ = -1;
  int err = 0;
  socklen_t len = sizeof err;
  ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
  if (err != 0) {
    ::close(fd);
    up_.tcp_failed(std::string("connect: ") + std::strerror(err));
    return poke();
  }
  tcp_.emplace(fd, *addr_);
  loop_.watch_readable(fd, [this] { readable(); });
  up_.set_time(EventLoop::now_ms());
  up_.tcp_connected();
  poke();
}

void SocketDriver::abort_connect() {
  if (connect_fd_ < 0) return;
  loop_.unwatch(connect_fd_);
  ::close(connect_fd_);
  connect_fd_ = -1;
}

void SocketDriver::readable() {
  if (!tcp_) return;
  uint8_t buf[4096];
  for (;;) {
    const long n = tcp_->recv(buf, sizeof buf);
    if (n == TcpConnection::kWouldBlock) break;
    if (n == TcpConnection::kClosed) return close_socket("the server closed the connection"), poke();
    if (n < 0) return close_socket("the connection broke"), poke();
    up_.set_time(EventLoop::now_ms());
    up_.receive(buf, size_t(n));
    if (!tcp_) return;
  }
  poke();
}

void SocketDriver::set_rate(uint64_t bps) {
  rate_bps_ = bps;
  tokens_ = 0;
  tokens_at_ms_ = EventLoop::now_ms();
  poke();
}

void SocketDriver::flush() {
  if (!tcp_) return;
  size_t allowed = SIZE_MAX;
  if (rate_bps_) {
    // A token bucket: rate / 8 bytes a second, at most 100 ms of them at once (16 KB at least).
    const int64_t now = EventLoop::now_ms();
    const double per_ms = double(rate_bps_) / 8000.0;
    tokens_ = std::min(tokens_ + double(now - tokens_at_ms_) * per_ms, std::max(per_ms * 100, 16384.0));
    tokens_at_ms_ = now;
    allowed = size_t(tokens_);
  }
  Bytes out = up_.take_output(allowed);
  if (rate_bps_) {
    tokens_ -= double(out.size());
    if (up_.has_output() && !rate_timer_)  // more is waiting: come back when tokens have grown
      rate_timer_ = loop_.add_timer(10, [this] {
        rate_timer_ = 0;
        poke();
      });
  }
  if (!out.empty() && !tcp_->send(out.data(), out.size())) return close_socket("the connection broke while sending");
  if (tcp_->has_pending() && !writable_watched_) {
    writable_watched_ = true;
    loop_.watch_writable(tcp_->fd(), [this] {
      if (!tcp_) return;
      if (!tcp_->flush()) return close_socket("the connection broke while sending"), poke();
      if (!tcp_->has_pending()) {
        writable_watched_ = false;
        loop_.unwatch_writable(tcp_->fd());
        poke();  // the window may let more go now
      }
    });
  }
}

void SocketDriver::close_socket(const std::string& why) {
  if (!tcp_) return;
  loop_.unwatch(tcp_->fd());
  writable_watched_ = false;
  tcp_.reset();  // closes: FIN
  up_.set_time(EventLoop::now_ms());
  up_.tcp_failed(why);
}

void SocketDriver::schedule() {
  const int64_t at = up_.next_deadline();
  if (at == timer_at_) return;
  if (timer_) loop_.cancel_timer(timer_);
  timer_ = 0;
  timer_at_ = at;
  if (at < 0) return;
  timer_ = loop_.add_timer(std::max<int64_t>(0, at - EventLoop::now_ms()), [this] {
    timer_ = 0;
    timer_at_ = -1;
    poke();
  });
}

}  // namespace wr::upload
