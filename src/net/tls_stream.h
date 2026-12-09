// tls_stream.h — a TLS connection that stays open, on the event loop (Step R4b).
//
// HttpsClient (R3b) opens a connection, sends one request, reads one response
// and closes. A WebSocket is the opposite: the connection stays open for hours
// and both sides write whenever they have something. TlsStream is that pipe,
// and nothing more:
//
//   open()      DNS, a NON-BLOCKING TCP connect, the TLS handshake (the server
//               always verified: chain to one of our roots, its name, its dates)
//   on_open     the handshake is done: write() works from now on
//   write()     plaintext in -> TLS records -> the socket (what the kernel does
//               not take at once is sent when the socket is writable again)
//   on_data     the socket -> TLS records -> plaintext out
//   on_closed   the connection is over, with the reason: DNS, connect, which
//               TLS check failed, the server closed, the connection broke
//
// Rules that keep the callbacks safe:
//   - on_open and on_data are called OUTSIDE the TLS session's own call stack
//     (after its receive() returned), so write() and close() may be called
//     from inside them.
//   - on_closed comes on a later loop turn, after the socket and the session
//     are gone, exactly once, and never after close() or the destructor.
//   - Do not DESTROY the stream from inside on_open or on_data; from on_closed
//     or any other loop callback is fine.
//
// Everything runs on the loop's thread. DNS (getaddrinfo) blocks it for its duration.

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"
#include "core/socket.h"
#include "core/tcp.h"
#include "tls/session.h"

namespace wr::net {

class TlsStream {
 public:
  struct Config {
    std::string host;                // DNS name or IP address: resolved, sent as SNI, checked in the certificate
    uint16_t port = 443;
    std::vector<Bytes> trust_roots;  // DER
    int connect_timeout_ms = 15000;  // until on_open
  };
  struct Events {
    std::function<void(const tls::Peer&)> on_open;
    std::function<void(const uint8_t* data, size_t size)> on_data;
    std::function<void(const std::string& why)> on_closed;
  };

  TlsStream(EventLoop& loop, Config config, Events events);
  ~TlsStream();
  TlsStream(const TlsStream&) = delete;
  TlsStream& operator=(const TlsStream&) = delete;

  void open();  // once; on_open or on_closed follows, never from inside open()
  // False before on_open and after the end.
  bool write(const uint8_t* data, size_t size);
  bool write(const std::string& s) { return write(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
  // Our own end: close_notify, then the socket. No on_closed follows.
  void close();
  bool is_open() const { return open_reported_ && !closing_; }

 private:
  void start();
  void connect_ready();
  void readable();
  bool after_receive();
  void pump();
  void shutdown(const std::string& why);  // the end we did not ask for: on_closed(why), later
  void teardown();

  EventLoop& loop_;
  Config config_;
  Events ev_;
  int connect_fd_ = -1;
  std::optional<SocketAddr> addr_;
  std::optional<TcpConnection> tcp_;
  std::unique_ptr<tls::Session> session_;
  tls::Peer peer_;
  Bytes rx_;               // plaintext the session produced during one receive()
  bool failed_ = false;    // the session reported a failure during receive()
  std::string fail_why_;
  bool peer_closed_ = false;
  bool open_reported_ = false;
  bool closing_ = false;
  EventLoop::TimerId timer_ = 0;
  std::shared_ptr<uint64_t> generation_ = std::make_shared<uint64_t>(0);  // late posted callbacks see a new number
};

}  // namespace wr::net
