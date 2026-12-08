// h2_server — Step C1.16: an HTTP/2 test server over plain TCP ("h2c, prior
// knowledge"), on 127.0.0.1 only. Every request gets ":status 200" and a short
// body; every frame in and out is printed, like `nghttp -v`.
//
//   ./build-cmaf/h2_server [port]                          (default 8080)
//   curl --http2-prior-knowledge http://127.0.0.1:8080/    a real HTTP/2 client (nghttp2 inside)
//   nghttp -v http://127.0.0.1:8080/                       nghttp2's own client, frame by frame
//
// Before HPACK (C1.17) it cannot read a request's header block — it prints its
// bytes — but it can ANSWER: ":status 200" is entry 8 of HPACK's static table,
// so the response's whole header block is the single byte 0x88.

#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>

#include "core/loop.h"
#include "core/tcp.h"
#include "http2/connection.h"

using namespace wr;
using namespace wr::http2;

namespace {

void print_frames(const char* arrow, const Bytes& bytes, size_t skip = 0) {
  FrameReader r(kLargestMaxFrameSize);
  r.feed(bytes.data() + skip, bytes.size() - skip);
  Frame f;
  while (r.next(f) == FrameReader::Result::frame) std::printf("  %s %s\n", arrow, describe(f).c_str());
}

struct Client {
  TcpConnection tcp;
  std::unique_ptr<Connection> h2;
  std::map<uint32_t, size_t> received;  // body bytes per stream
};

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // a line at a time, also into a file or pipe
  const uint16_t port = uint16_t(argc > 1 ? std::atoi(argv[1]) : 8080);
  EventLoop loop;
  TcpListener listener;
  if (!listener.listen(port, "127.0.0.1")) {
    std::fprintf(stderr, "cannot listen on 127.0.0.1:%u\n", port);
    return 1;
  }
  std::printf("HTTP/2 (h2c, prior knowledge) on http://127.0.0.1:%u/\n", port);
  std::map<int, std::unique_ptr<Client>> clients;

  auto flush = [&](Client& c) {
    Bytes out = c.h2->take_output();
    if (!out.empty()) {
      print_frames("->", out);
      c.tcp.send(out.data(), out.size());
    }
    if (c.tcp.has_pending()) loop.watch_writable(c.tcp.fd(), [&c] { c.tcp.flush(); });
  };

  loop.watch_readable(listener.fd(), [&] {
    while (auto tcp = listener.accept()) {
      auto c = std::make_unique<Client>();
      c->tcp = std::move(*tcp);
      Client* cp = c.get();
      std::printf("connection from %s\n", cp->tcp.peer().to_string().c_str());
      Connection::Events ev;
      ev.on_frame = [](const Frame& f) { std::printf("  <- %s\n", describe(f).c_str()); };
      auto respond = [cp](uint32_t stream) {
        const std::string body = "hello from wr::http2 (C1.16), stream " + std::to_string(stream) + ", " +
                                 std::to_string(cp->received[stream]) + " body bytes received\n";
        cp->h2->send_headers(stream, Bytes{0x88}, false);  // :status 200
        cp->h2->send_data(stream, reinterpret_cast<const uint8_t*>(body.data()), body.size(), true);
      };
      ev.on_headers = [respond](uint32_t stream, const Bytes&, bool end_stream) {
        if (end_stream) respond(stream);  // a request without a body: answer now
      };
      ev.on_data = [cp, respond](uint32_t stream, const uint8_t*, size_t n, bool end_stream) {
        cp->received[stream] += n;
        if (end_stream) respond(stream);
      };
      c->h2 = std::make_unique<Connection>(Role::server, ev, [] {
        Settings s;
        s.max_concurrent_streams = 100;
        return s;
      }());
      c->h2->start();
      const int fd = c->tcp.fd();
      clients[fd] = std::move(c);
      flush(*cp);
      loop.watch_readable(fd, [&, fd] {
        Client& cl = *clients[fd];
        uint8_t buf[16384];
        for (;;) {
          long n = cl.tcp.recv(buf, sizeof buf);
          if (n == TcpConnection::kWouldBlock) break;
          if (n <= 0) {  // closed or broken
            std::printf("connection closed%s\n", cl.h2->closed() ? (std::string(" (") + error_name(cl.h2->error()) + ")").c_str() : "");
            loop.unwatch(fd);
            clients.erase(fd);
            return;
          }
          cl.h2->receive(buf, size_t(n));
          flush(cl);
        }
      });
    }
  });
  loop.run();
  return 0;
}
