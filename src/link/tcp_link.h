// link/tcp_link.h — a Link over one TCP connection.
//
//   signaling program:  TcpLink::listen(9000)       waits for the streamer
//   streamer program:   TcpLink::connect(host:9000) retries every second
//
// Either program may start first, stop, and start again: the link goes down
// and comes back, and the bridges above it handle the rest (the streamer
// announces "ready" each time). Same roles as on the hardware: the always-on
// side waits, the side that wakes up reaches out.
//
// One peer at a time: a second connection replaces the first (a restarted
// streamer must be able to get back in even if the old connection lingers).

#pragma once

#include <optional>
#include <string>

#include "core/loop.h"
#include "core/tcp.h"
#include "link/link.h"

namespace wr::link {

class TcpLink : public Link {
 public:
  explicit TcpLink(EventLoop& loop) : loop_(loop) {}
  ~TcpLink() override;

  // The waiting side. ip "127.0.0.1": only programs on this machine may connect —
  // the link carries ICE passwords and has no encryption of its own.
  bool listen(uint16_t port, const std::string& ip = "127.0.0.1");
  uint16_t listen_port() const { return listener_.local_addr().port(); }

  // The side that reaches out; keeps trying every `retry_ms` while down.
  void connect(const SocketAddr& to, int64_t retry_ms = 1000);

  bool send(const Bytes& frame) override;
  bool up() const override { return conn_.has_value(); }

  void drop();  // close the connection (the link goes down); tests, shutdown

 private:
  void adopt(TcpConnection c);
  void on_readable();
  void on_writable();
  void down();
  void try_connect();

  EventLoop& loop_;
  TcpListener listener_;
  bool listening_ = false;
  std::optional<TcpConnection> conn_;
  FrameReader reader_;
  SocketAddr target_;
  int64_t retry_ms_ = 0;  // > 0: we are the connecting side
  EventLoop::TimerId retry_timer_ = 0;
};

}  // namespace wr::link
