// h2_server — Steps C1.16-C1.18a: an HTTP/2 test server over plain TCP ("h2c,
// prior knowledge"), on 127.0.0.1 only. Every frame in and out is printed, like
// `nghttp -v`, and every header block decoded.
//
//   ./build-cmaf/h2_server [port] [--quiet]                (default 8080)
//   curl --http2-prior-knowledge http://127.0.0.1:8080/    a real HTTP/2 client (nghttp2 inside)
//   nghttp -v http://127.0.0.1:8080/                       nghttp2's own client, frame by frame
//   h2spec -h 127.0.0.1 -p 8080                            the HTTP/2 conformance suite
//
// What it does with a request (C1.18a): checks it (message.h: lowercase names,
// pseudo-headers, connection-specific fields — a bad one is a stream error),
// counts the body against content-length, and answers ":status 200" with a
// short text — no body for HEAD. Flow control is the connection's: a body that
// does not fit the client's window waits for WINDOW_UPDATE. After a connection
// error the GOAWAY goes out and the TCP connection is closed.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include "core/loop.h"
#include "core/tcp.h"
#include "http2/connection.h"
#include "http2/hpack.h"
#include "http2/message.h"

using namespace wr;
using namespace wr::http2;

namespace {

bool quiet = false;

void print_frames(const char* arrow, const Bytes& bytes) {
  if (quiet) return;
  FrameReader r(kLargestMaxFrameSize);
  r.feed(bytes.data(), bytes.size());
  Frame f;
  while (r.next(f) == FrameReader::Result::frame) std::printf("  %s %s\n", arrow, describe(f).c_str());
}

struct Request {
  RequestInfo info;
  int64_t received = 0;  // body bytes so far
};

struct Client {
  TcpConnection tcp;
  std::unique_ptr<Connection> h2;
  hpack::Decoder decoder;  // the peer's dynamic table: one per connection, every block in order
  std::map<uint32_t, Request> requests;
};

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // a line at a time, also into a file or pipe
  uint16_t port = 8080;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--quiet") == 0) quiet = true;
    else port = uint16_t(std::atoi(argv[i]));
  }
  EventLoop loop;
  TcpListener listener;
  if (!listener.listen(port, "127.0.0.1")) {
    std::fprintf(stderr, "cannot listen on 127.0.0.1:%u\n", port);
    return 1;
  }
  std::printf("HTTP/2 (h2c, prior knowledge) on http://127.0.0.1:%u/\n", port);
  std::map<int, std::unique_ptr<Client>> clients;

  auto drop = [&](int fd, const char* why) {
    if (!quiet) std::printf("connection closed (%s)\n", why);
    loop.unwatch(fd);
    clients.erase(fd);
  };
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
      if (!quiet) std::printf("connection from %s\n", cp->tcp.peer().to_string().c_str());
      Connection::Events ev;
      ev.on_frame = [](const Frame& f) {
        if (!quiet) std::printf("  <- %s\n", describe(f).c_str());
      };
      auto respond = [cp](uint32_t stream) {
        const Request& r = cp->requests[stream];
        Bytes block;
        hpack::Encoder().encode({{":status", "200"}, {"content-type", "text/plain"}, {"server", "wr-http2"}}, block);
        if (r.info.method == "HEAD") {  // a HEAD response has no body
          cp->h2->send_headers(stream, block, true);
        } else {
          const std::string body = "hello from wr::http2, stream " + std::to_string(stream) + ", " +
                                   std::to_string(r.received) + " body bytes received\n";
          cp->h2->send_headers(stream, block, false);
          cp->h2->send_data(stream, reinterpret_cast<const uint8_t*>(body.data()), body.size(), true);
        }
        cp->requests.erase(stream);
      };
      // A request is complete: its body must be what content-length said.
      auto complete = [cp, respond](uint32_t stream) {
        const Request& r = cp->requests[stream];
        if (r.info.content_length >= 0 && r.info.content_length != r.received) {
          cp->h2->send_rst_stream(stream, Error::protocol_error);
          cp->requests.erase(stream);
          return;
        }
        respond(stream);
      };
      auto decode = [cp](const Bytes& block, hpack::HeaderList& headers) {
        std::string why;
        if (cp->decoder.decode(block, headers, &why)) return true;
        cp->h2->goaway(Error::compression_error, why);  // the decoder is out of step for good
        return false;
      };
      ev.on_discarded_headers = [decode](uint32_t, const Bytes& block) {
        hpack::HeaderList unused;
        decode(block, unused);  // keeps the dynamic table in step
      };
      ev.on_headers = [cp, decode, complete](uint32_t stream, const Bytes& block, bool end_stream) {
        hpack::HeaderList headers;
        if (!decode(block, headers)) return;
        if (!quiet)
          for (const auto& h : headers) std::printf("     %s: %s%s\n", h.name.c_str(), h.value.c_str(), h.sensitive ? "  (never indexed)" : "");
        std::string why;
        const bool trailers = cp->requests.count(stream) != 0;
        const bool ok = trailers ? check_trailers(headers, &why) : check_request(headers, &cp->requests[stream].info, &why);
        if (!ok) {
          if (!quiet) std::printf("     malformed: %s\n", why.c_str());
          cp->h2->send_rst_stream(stream, Error::protocol_error);
          cp->requests.erase(stream);
          return;
        }
        if (end_stream) complete(stream);
      };
      ev.on_data = [cp, complete](uint32_t stream, const uint8_t*, size_t n, bool end_stream) {
        auto it = cp->requests.find(stream);
        if (it == cp->requests.end()) return;
        it->second.received += int64_t(n);
        if (it->second.info.content_length >= 0 && it->second.received > it->second.info.content_length) {
          cp->h2->send_rst_stream(stream, Error::protocol_error);  // more body than content-length
          cp->requests.erase(it);
          return;
        }
        if (end_stream) complete(stream);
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
          if (n <= 0) return drop(fd, "by the client");
          cl.h2->receive(buf, size_t(n));
          flush(cl);
          if (cl.h2->closed()) {  // a connection error: the GOAWAY is out — close (§5.4.1)
            while (cl.tcp.has_pending() && cl.tcp.flush()) {
            }
            return drop(fd, error_name(cl.h2->error()));
          }
        }
      });
    }
  });
  loop.run();
  return 0;
}
