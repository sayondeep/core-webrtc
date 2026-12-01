// tcp.h — TCP listener and connection (Step 10).
//
// Signaling needs RELIABLE delivery: an SDP offer with one byte missing is
// useless. So signaling runs over TCP (HTTP, WebSocket — and Matter's CASE
// sessions for cameras), while media stays on UDP.
//
// How TCP differs from the UDP socket of Step 1:
//
//   UDP                               TCP
//   ---                               ---
//   no connection                     listen() -> accept() gives one socket PER client
//   sendto()/recvfrom() = datagrams   send()/recv() = an endless BYTE STREAM
//   message boundaries preserved      NO boundaries: one send() may arrive as three
//                                     recv()s, or three sends as one recv()
//   lost = lost                       lost = retransmitted by the kernel, in order
//   send never blocks on the peer     send() takes only what fits in the send buffer
//
// The "no boundaries" row is why every protocol on top of TCP needs FRAMING:
// HTTP uses "\r\n\r\n" + Content-Length, WebSocket uses a length field (Step 11).
//
// Same BSD calls on macOS, Linux and lwIP (ESP32), so no platform code here.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "core/bytes.h"
#include "core/socket.h"

namespace wr {

// One accepted, non-blocking TCP connection. Move-only (owns the file descriptor).
class TcpConnection {
 public:
  // recv() results that are not a byte count:
  static constexpr long kClosed = 0;       // peer closed the connection (FIN)
  static constexpr long kWouldBlock = -1;  // nothing to read right now
  static constexpr long kError = -2;       // connection broken (reset, etc.)

  TcpConnection() = default;
  TcpConnection(int fd, const SocketAddr& peer) : fd_(fd), peer_(peer) {}

  // Step 17b — the CLIENT side: connect to a listening socket. Blocks until the
  // connection is made or refused (instant on localhost; for far hosts a
  // non-blocking connect would be needed). nullopt: nobody listens there (yet).
  static std::optional<TcpConnection> connect(const SocketAddr& to);
  ~TcpConnection();
  TcpConnection(TcpConnection&& o) noexcept;
  TcpConnection& operator=(TcpConnection&& o) noexcept;
  TcpConnection(const TcpConnection&) = delete;
  TcpConnection& operator=(const TcpConnection&) = delete;

  int fd() const { return fd_; }
  const SocketAddr& peer() const { return peer_; }

  // Read whatever has arrived (possibly a fragment of a message, possibly
  // several messages). Returns a byte count > 0, or one of the constants above.
  long recv(uint8_t* buf, size_t cap);

  // Queue data for sending and push out as much as the kernel accepts now.
  // If has_pending() is true afterwards, call flush() when the socket becomes
  // writable. Returns false if the connection is broken.
  bool send(const uint8_t* data, size_t len);
  bool send(const std::string& s) { return send(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
  bool flush();
  bool has_pending() const { return !out_.empty(); }

  void close();

 private:
  int fd_ = -1;
  SocketAddr peer_;
  Bytes out_;  // bytes accepted by send() but not yet by the kernel
};

// A listening socket: accept() hands out one TcpConnection per client.
class TcpListener {
 public:
  TcpListener() = default;
  ~TcpListener();
  TcpListener(const TcpListener&) = delete;
  TcpListener& operator=(const TcpListener&) = delete;

  bool listen(uint16_t port, const std::string& ip = "0.0.0.0");

  // Non-blocking: nullopt when no client is waiting. Watch fd() for readable.
  std::optional<TcpConnection> accept();

  int fd() const { return fd_; }
  SocketAddr local_addr() const;

 private:
  int fd_ = -1;
};

}  // namespace wr
