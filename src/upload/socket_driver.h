// socket_driver.h — Step C1.20a: an Uploader on a real socket, driven by an
// EventLoop (wr_base: POSIX on the desktop, lwIP on the ESP32).
//
// The Uploader decides; this moves bytes and keeps time:
//   - wants_connection(): resolve the host, open a NON-BLOCKING connect, and
//     learn from "writable" whether it worked. TcpConnection::connect() blocks
//     until the OS gives up (over a minute); DASH-IF wants about one segment
//     duration — the Uploader's deadline ends a connect that takes longer.
//   - bytes in → receive(); take_output() → the socket.
//   - next_deadline() → a timer that calls poke().
//   - wants_close() → close the socket, then tcp_failed().
// Call poke() after handing the Uploader anything (a frame pushed into the
// session): it sends what became ready. DNS (getaddrinfo) still blocks — on
// the recorder's own thread that only delays its uploads.

#pragma once

#include <memory>
#include <optional>

#include "core/loop.h"
#include "core/socket.h"
#include "core/tcp.h"
#include "upload/uploader.h"

namespace wr::upload {

class SocketDriver {
 public:
  SocketDriver(EventLoop& loop, Uploader& uploader);
  ~SocketDriver();
  SocketDriver(const SocketDriver&) = delete;
  SocketDriver& operator=(const SocketDriver&) = delete;

  void poke();
  // C1.23a: at most `bits_per_second` onto the network (0: no limit) — e.g. while live view needs
  // the link. Below the video bitrate the uploader's backlog grows to its budget, then the oldest
  // segments go (and are replaced by filler); the camera is never slowed.
  void set_rate(uint64_t bits_per_second);
  uint64_t rate() const { return rate_bps_; }
  bool socket_open() const { return tcp_.has_value() || connect_fd_ >= 0; }

 private:
  void start_connect();
  void connect_ready();
  void abort_connect();
  void readable();
  void flush();
  void close_socket(const std::string& why);
  void schedule();

  EventLoop& loop_;
  Uploader& up_;
  int connect_fd_ = -1;  // a connect in progress
  std::optional<SocketAddr> addr_;
  std::optional<TcpConnection> tcp_;
  EventLoop::TimerId timer_ = 0;
  int64_t timer_at_ = -1;
  bool writable_watched_ = false;
  bool in_poke_ = false;
  uint64_t rate_bps_ = 0;
  double tokens_ = 0;            // bytes that may go now
  int64_t tokens_at_ms_ = 0;
  EventLoop::TimerId rate_timer_ = 0;
};

}  // namespace wr::upload
