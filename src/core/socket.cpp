#include "core/socket.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netdb.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace wr {

// ---------------------------------------------------------------------------
// SocketAddr
// ---------------------------------------------------------------------------

std::optional<SocketAddr> SocketAddr::resolve(const std::string& host, uint16_t port) {
  addrinfo hints{};
  hints.ai_family = AF_INET;        // IPv4 only for now — keeps every later step simpler
  hints.ai_socktype = SOCK_DGRAM;

  addrinfo* res = nullptr;
  std::string port_str = std::to_string(port);
  int rc = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
  if (rc != 0 || !res) {
#ifdef ESP_PLATFORM
    std::fprintf(stderr, "resolve(%s): getaddrinfo error %d\n", host.c_str(), rc);  // lwIP has no gai_strerror
#else
    std::fprintf(stderr, "resolve(%s): %s\n", host.c_str(), gai_strerror(rc));
#endif
    return std::nullopt;
  }
  SocketAddr a = from_raw(res->ai_addr, socklen_t(res->ai_addrlen));
  freeaddrinfo(res);
  return a;
}

std::optional<SocketAddr> SocketAddr::from_ipv4(const std::string& ip, uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1) return std::nullopt;
  return from_raw(reinterpret_cast<const sockaddr*>(&a), sizeof a);
}

SocketAddr SocketAddr::from_raw(const sockaddr* sa, socklen_t len) {
  SocketAddr a;
  std::memcpy(&a.ss_, sa, len);
  a.len_ = len;
  return a;
}

std::string SocketAddr::ip() const {
  char buf[INET6_ADDRSTRLEN] = {0};
  if (family() == AF_INET) {
    auto* in = reinterpret_cast<const sockaddr_in*>(&ss_);
    inet_ntop(AF_INET, &in->sin_addr, buf, sizeof buf);
  } else if (family() == AF_INET6) {
    auto* in6 = reinterpret_cast<const sockaddr_in6*>(&ss_);
    inet_ntop(AF_INET6, &in6->sin6_addr, buf, sizeof buf);
  }
  return buf;
}

uint16_t SocketAddr::port() const {
  // sin_port is stored in NETWORK byte order inside the struct; ntohs converts.
  if (family() == AF_INET) return ntohs(reinterpret_cast<const sockaddr_in*>(&ss_)->sin_port);
  if (family() == AF_INET6) return ntohs(reinterpret_cast<const sockaddr_in6*>(&ss_)->sin6_port);
  return 0;
}

std::string SocketAddr::to_string() const {
  if (family() == AF_INET6) return "[" + ip() + "]:" + std::to_string(port());
  return ip() + ":" + std::to_string(port());
}

bool SocketAddr::operator==(const SocketAddr& o) const {
  return family() == o.family() && ip() == o.ip() && port() == o.port();
}

// ---------------------------------------------------------------------------
// UdpSocket
// ---------------------------------------------------------------------------

UdpSocket::~UdpSocket() { close(); }

UdpSocket::UdpSocket(UdpSocket&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }

UdpSocket& UdpSocket::operator=(UdpSocket&& o) noexcept {
  if (this != &o) {
    close();
    fd_ = o.fd_;
    o.fd_ = -1;
  }
  return *this;
}

void UdpSocket::close() {
  if (fd_ >= 0) ::close(fd_);
  fd_ = -1;
}

bool UdpSocket::bind(uint16_t port, const std::string& ip) {
  close();
  fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd_ < 0) {
    std::perror("socket");
    return false;
  }

  // Allow quick restarts of a server on the same port.
  int one = 1;
  setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

  // Non-blocking: recv returns immediately with EAGAIN instead of waiting.
  // The event loop (loop.h) tells us WHEN data is ready, so we never block.
  int flags = fcntl(fd_, F_GETFL, 0);
  fcntl(fd_, F_SETFL, flags | O_NONBLOCK);

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);  // host -> network byte order
  if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
    std::fprintf(stderr, "bind: bad ip %s\n", ip.c_str());
    close();
    return false;
  }
  if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
    std::perror("bind");
    close();
    return false;
  }
  return true;
}

bool UdpSocket::bind_shared(uint16_t port) {
  close();
  fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd_ < 0) return false;
  int one = 1;
  setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
  setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
  int flags = fcntl(fd_, F_GETFL, 0);
  fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
    close();
    return false;
  }
  return true;
}

bool UdpSocket::join_multicast(const std::string& group, const std::string& interface_ip) {
  ip_mreq mreq{};
  in_addr iface{};
  if (inet_pton(AF_INET, group.c_str(), &mreq.imr_multiaddr) != 1) return false;
  if (inet_pton(AF_INET, interface_ip.c_str(), &iface) != 1) return false;
  mreq.imr_interface = iface;
  if (setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) < 0) return false;
  setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof iface);
  return true;
}

long UdpSocket::send_to(const uint8_t* data, size_t len, const SocketAddr& to) {
  ssize_t n = ::sendto(fd_, data, len, 0, to.raw(), to.raw_len());
  if (n < 0) {
    // Step 39: "no room right now" (lwIP: the netif refused the packet, its
    // queue to the Wi-Fi chip is full). Not an error of this packet.
    if (errno == ENOBUFS || errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM) return kBusy;
    std::perror("sendto");
  }
  return long(n);
}

long UdpSocket::recv_from(uint8_t* buf, size_t cap, SocketAddr& from) {
  sockaddr_storage ss{};
  socklen_t len = sizeof ss;
  ssize_t n = ::recvfrom(fd_, buf, cap, 0, reinterpret_cast<sockaddr*>(&ss), &len);
  if (n < 0) {
    if (errno != EAGAIN && errno != EWOULDBLOCK) std::perror("recvfrom");
    return -1;
  }
  from = SocketAddr::from_raw(reinterpret_cast<sockaddr*>(&ss), len);
  return long(n);
}

SocketAddr UdpSocket::local_addr() const {
  sockaddr_storage ss{};
  socklen_t len = sizeof ss;
  getsockname(fd_, reinterpret_cast<sockaddr*>(&ss), &len);
  return SocketAddr::from_raw(reinterpret_cast<sockaddr*>(&ss), len);
}

}  // namespace wr
