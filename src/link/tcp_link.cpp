#include "link/tcp_link.h"

namespace wr::link {

TcpLink::~TcpLink() {
  if (retry_timer_) loop_.cancel_timer(retry_timer_);
  if (conn_) loop_.unwatch(conn_->fd());
  if (listening_) loop_.unwatch(listener_.fd());
}

bool TcpLink::listen(uint16_t port, const std::string& ip) {
  if (!listener_.listen(port, ip)) return false;
  listening_ = true;
  loop_.watch_readable(listener_.fd(), [this] {
    while (auto c = listener_.accept()) {
      if (conn_) down();  // the newcomer replaces the old connection
      adopt(std::move(*c));
    }
  });
  return true;
}

void TcpLink::connect(const SocketAddr& to, int64_t retry_ms) {
  target_ = to;
  retry_ms_ = retry_ms;
  try_connect();
}

void TcpLink::try_connect() {
  retry_timer_ = 0;
  if (conn_) return;
  if (auto c = TcpConnection::connect(target_)) return adopt(std::move(*c));
  // Nobody listens yet: the other program has not started. Try again later.
  retry_timer_ = loop_.add_timer(retry_ms_, [this] { try_connect(); });
}

void TcpLink::adopt(TcpConnection c) {
  conn_ = std::move(c);
  reader_.reset();
  loop_.watch_readable(conn_->fd(), [this] { on_readable(); });
  if (on_state) on_state(true);
}

void TcpLink::down() {
  if (!conn_) return;
  loop_.unwatch(conn_->fd());
  conn_.reset();  // closes the socket
  if (on_state) on_state(false);
  if (retry_ms_ > 0 && !retry_timer_) retry_timer_ = loop_.add_timer(retry_ms_, [this] { try_connect(); });
}

void TcpLink::drop() { down(); }

bool TcpLink::send(const Bytes& frame) {
  if (!conn_ || frame.size() > kMaxFrame) return false;
  Bytes wire = add_frame_header(frame);
  if (!conn_->send(wire.data(), wire.size())) {
    down();
    return false;
  }
  // TCP took only part of it? Finish when the socket has room again (Step 10).
  if (conn_->has_pending()) loop_.watch_writable(conn_->fd(), [this] { on_writable(); });
  return true;
}

void TcpLink::on_writable() {
  if (!conn_) return;
  if (!conn_->flush()) return down();
  if (!conn_->has_pending()) loop_.unwatch_writable(conn_->fd());
}

void TcpLink::on_readable() {
  uint8_t buf[4096];
  while (conn_) {
    long n = conn_->recv(buf, sizeof buf);
    if (n == TcpConnection::kWouldBlock) return;
    if (n <= 0) return down();  // closed by the other program, or broken
    int fd = conn_->fd();
    bool ok = reader_.feed(buf, size_t(n), [this](const Bytes& f) {
      if (on_frame) on_frame(f);
    });
    if (!conn_ || conn_->fd() != fd) return;  // a callback dropped or replaced the connection
    if (!ok) return down();                   // lost step with the sender
  }
}

}  // namespace wr::link
