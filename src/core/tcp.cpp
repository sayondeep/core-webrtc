#include "core/tcp.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

namespace wr {

static void set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// Writing to a connection the peer already closed raises SIGPIPE on Unix,
// which kills the process by default. We want an error return instead.
//   macOS : per-socket option SO_NOSIGPIPE
//   Linux : per-call flag MSG_NOSIGNAL
//   lwIP  : has no signals at all
static void disable_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
  (void)fd;
#endif
}

#ifdef MSG_NOSIGNAL
static constexpr int kSendFlags = MSG_NOSIGNAL;
#else
static constexpr int kSendFlags = 0;
#endif

// ---------------------------------------------------------------------------
// TcpConnection
// ---------------------------------------------------------------------------

TcpConnection::~TcpConnection() { close(); }

TcpConnection::TcpConnection(TcpConnection&& o) noexcept
    : fd_(o.fd_), peer_(o.peer_), out_(std::move(o.out_)) {
  o.fd_ = -1;
}

TcpConnection& TcpConnection::operator=(TcpConnection&& o) noexcept {
  if (this != &o) {
    close();
    fd_ = o.fd_;
    peer_ = o.peer_;
    out_ = std::move(o.out_);
    o.fd_ = -1;
  }
  return *this;
}

void TcpConnection::close() {
  if (fd_ >= 0) ::close(fd_);  // sends FIN: the peer's recv() will return 0
  fd_ = -1;
}

std::optional<TcpConnection> TcpConnection::connect(const SocketAddr& to) {
  int fd = ::socket(to.family(), SOCK_STREAM, 0);
  if (fd < 0) return std::nullopt;
  if (::connect(fd, to.raw(), to.raw_len()) < 0) {  // the three-way handshake happens here
    ::close(fd);
    return std::nullopt;
  }
  set_nonblocking(fd);
  disable_sigpipe(fd);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  return TcpConnection(fd, to);
}

long TcpConnection::recv(uint8_t* buf, size_t cap) {
  ssize_t n = ::recv(fd_, buf, cap, 0);
  if (n > 0) return long(n);
  if (n == 0) return kClosed;  // orderly shutdown by the peer
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return kWouldBlock;
  return kError;
}

bool TcpConnection::send(const uint8_t* data, size_t len) {
  out_.insert(out_.end(), data, data + len);
  return flush();
}

bool TcpConnection::flush() {
  while (!out_.empty()) {
    ssize_t n = ::send(fd_, out_.data(), out_.size(), kSendFlags);
    if (n > 0) {
      // The kernel took n bytes — possibly fewer than we offered.
      out_.erase(out_.begin(), out_.begin() + n);
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      return true;  // send buffer full: keep the rest, wait for "writable"
    }
    return false;  // broken connection
  }
  return true;
}

// ---------------------------------------------------------------------------
// TcpListener
// ---------------------------------------------------------------------------

TcpListener::~TcpListener() {
  if (fd_ >= 0) ::close(fd_);
}

bool TcpListener::listen(uint16_t port, const std::string& ip) {
  fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd_ < 0) {
    std::perror("socket");
    return false;
  }
  int one = 1;
  setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);  // quick restarts
  set_nonblocking(fd_);

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
    std::fprintf(stderr, "listen: bad ip %s\n", ip.c_str());
    return false;
  }
  if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
    std::perror("bind");
    return false;
  }
  // The kernel completes TCP handshakes on our behalf and queues up to 16
  // finished connections until we accept() them.
  if (::listen(fd_, 16) < 0) {
    std::perror("listen");
    return false;
  }
  return true;
}

std::optional<TcpConnection> TcpListener::accept() {
  sockaddr_storage ss{};
  socklen_t len = sizeof ss;
  int cfd = ::accept(fd_, reinterpret_cast<sockaddr*>(&ss), &len);
  if (cfd < 0) return std::nullopt;  // EAGAIN: nobody waiting

  set_nonblocking(cfd);
  disable_sigpipe(cfd);
  // Nagle's algorithm delays small writes to merge them into fewer packets.
  // Signaling messages are small and time-sensitive, so turn it off.
  int one = 1;
  setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

  return TcpConnection(cfd, SocketAddr::from_raw(reinterpret_cast<sockaddr*>(&ss), len));
}

SocketAddr TcpListener::local_addr() const {
  sockaddr_storage ss{};
  socklen_t len = sizeof ss;
  getsockname(fd_, reinterpret_cast<sockaddr*>(&ss), &len);
  return SocketAddr::from_raw(reinterpret_cast<sockaddr*>(&ss), len);
}

}  // namespace wr
