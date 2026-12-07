// socket.h — thin wrappers over BSD sockets (the same API exists in lwIP on ESP32).
//
// WebRTC media runs over UDP. Why not TCP?
//   - TCP retransmits lost packets and delivers strictly in order. For live video,
//     a frame that arrives 300 ms late is useless — better to skip it.
//   - UDP just delivers datagrams (or doesn't). WebRTC builds its OWN reliability
//     on top, choosing per packet: NACK-retransmit some, drop others.
//   - NAT traversal (STUN/TURN hole punching) works far better with UDP.
//
// A UDP socket is identified by (local IP, local port). Each packet you receive
// tells you who sent it. A "connection" in WebRTC terms is just the 5-tuple
// (protocol, local ip, local port, remote ip, remote port) that ICE picked.

#pragma once

#include <netinet/in.h>
#include <sys/socket.h>

#include <cstdint>
#include <optional>
#include <string>

namespace wr {

// An IPv4 or IPv6 address + port. Wraps sockaddr_storage, which is big enough
// to hold either kind.
class SocketAddr {
 public:
  SocketAddr() = default;

  // DNS lookup (blocking). "stun.l.google.com" -> 74.125.x.x. Prefers IPv4.
  static std::optional<SocketAddr> resolve(const std::string& host, uint16_t port);

  // Step 16 — from an IPv4 literal, WITHOUT DNS: "192.168.0.7" works, a name
  // ("x.local", "example.com") gives nullopt. Used for remote ICE candidates:
  // a blocking lookup of an address the other side chose would be a gift to an attacker.
  static std::optional<SocketAddr> from_ipv4(const std::string& ip, uint16_t port);

  // Build from what recvfrom() hands us.
  static SocketAddr from_raw(const sockaddr* sa, socklen_t len);

  const sockaddr* raw() const { return reinterpret_cast<const sockaddr*>(&ss_); }
  socklen_t raw_len() const { return len_; }
  int family() const { return ss_.ss_family; }  // AF_INET or AF_INET6
  bool valid() const { return len_ != 0; }

  std::string ip() const;     // "192.168.1.10"
  uint16_t port() const;      // host byte order
  std::string to_string() const;  // "192.168.1.10:3478"

  bool operator==(const SocketAddr& o) const;
  bool operator!=(const SocketAddr& o) const { return !(*this == o); }

 private:
  sockaddr_storage ss_{};
  socklen_t len_ = 0;
};

// A non-blocking UDP socket. Move-only (owns the file descriptor).
class UdpSocket {
 public:
  UdpSocket() = default;
  ~UdpSocket();
  UdpSocket(UdpSocket&& o) noexcept;
  UdpSocket& operator=(UdpSocket&& o) noexcept;
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;

  // Create the socket and bind it. port 0 = "OS, pick any free port" (clients).
  // Returns false and prints the reason on failure.
  bool bind(uint16_t port, const std::string& ip = "0.0.0.0");

  // Step 39 (mDNS): bind to a port another program also listens on, e.g.
  // 5353, which the system's mDNS responder (or Matter's) holds too. Adds
  // SO_REUSEPORT where it exists (macOS, Linux); lwIP shares with SO_REUSEADDR.
  bool bind_shared(uint16_t port);
  // Join a multicast group on the interface with address `interface_ip`, and
  // send multicast from that interface. False if the system refuses.
  bool join_multicast(const std::string& group, const std::string& interface_ip);

  // Returns bytes sent, -1 on error, or kBusy: the link cannot take the
  // packet NOW (ENOBUFS / EAGAIN: on the P4, esp-hosted's queue to the Wi-Fi
  // chip is full). Busy is not printed: the caller can try again shortly.
  static constexpr long kBusy = -2;
  long send_to(const uint8_t* data, size_t len, const SocketAddr& to);

  // Non-blocking receive. Returns bytes received, or -1 if nothing is waiting
  // (EAGAIN) or on error. `from` is filled with the sender's address.
  long recv_from(uint8_t* buf, size_t cap, SocketAddr& from);

  int fd() const { return fd_; }
  SocketAddr local_addr() const;  // useful after bind(0) to learn the chosen port

 private:
  void close();
  int fd_ = -1;
};

}  // namespace wr
