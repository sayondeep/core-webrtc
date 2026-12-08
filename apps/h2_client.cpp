// h2_client — Steps C1.16-C1.17: an HTTP/2 client over plain TCP ("h2c, prior
// knowledge"): preface, SETTINGS, a PING, one GET; every frame in and out is
// printed, like `nghttp -v`, and the header blocks decoded (HPACK). Then a
// clean GOAWAY.
//
//   ./build-cmaf/h2_client 127.0.0.1 8080 [/path]     our h2_server
//   nghttpd --no-tls 8081  ...  h2_client 127.0.0.1 8081   nghttp2's own server
//
// The request's header block comes from the HPACK encoder (C1.17): static-table
// entries as one byte (:method GET = 82, :scheme http = 86, :path / = 84), the
// rest as literals, Huffman-coded when shorter.

#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/loop.h"
#include "core/socket.h"
#include "core/tcp.h"
#include "http2/connection.h"
#include "http2/hpack.h"

using namespace wr;
using namespace wr::http2;

namespace {

void print_frames(const char* arrow, const Bytes& bytes, size_t skip = 0) {
  FrameReader r(kLargestMaxFrameSize);
  r.feed(bytes.data() + skip, bytes.size() - skip);
  Frame f;
  while (r.next(f) == FrameReader::Result::frame) std::printf("  %s %s\n", arrow, describe(f).c_str());
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // a line at a time, also into a file or pipe
  if (argc < 3) {
    std::fprintf(stderr, "usage: h2_client <ip> <port> [/path]\n");
    return 2;
  }
  const std::string host = argv[1], path = argc > 3 ? argv[3] : "/";
  const uint16_t port = uint16_t(std::atoi(argv[2]));
  auto addr = SocketAddr::from_ipv4(host, port);
  auto tcp = addr ? TcpConnection::connect(*addr) : std::nullopt;
  if (!tcp) {
    std::fprintf(stderr, "cannot connect to %s:%u\n", host.c_str(), port);
    return 1;
  }

  EventLoop loop;
  bool response_done = false, ping_done = false;
  int status = 1;
  std::string body;
  Connection::Events ev;
  ev.on_frame = [](const Frame& f) { std::printf("  <- %s\n", describe(f).c_str()); };
  ev.on_data = [&](uint32_t, const uint8_t* d, size_t n, bool end) {
    body.append(d, d + n);
    response_done = response_done || end;
  };
  hpack::Decoder decoder;  // the server's dynamic table, for this connection
  Connection* conn = nullptr;
  ev.on_headers = [&](uint32_t, const Bytes& block, bool end) {
    hpack::HeaderList headers;
    std::string why;
    if (!decoder.decode(block, headers, &why)) {
      conn->goaway(Error::compression_error, why);
      return;
    }
    for (const auto& h : headers) std::printf("     %s: %s\n", h.name.c_str(), h.value.c_str());
    response_done = response_done || end;
  };
  ev.on_ping_ack = [&](const std::array<uint8_t, 8>&) { ping_done = true; };
  Connection h2(Role::client, ev);
  conn = &h2;

  bool first_output = true;
  auto flush = [&] {
    Bytes out = h2.take_output();
    if (out.empty()) return;
    if (first_output) std::printf("  -> (preface) %s", "PRI * HTTP/2.0\\r\\n\\r\\nSM\\r\\n\\r\\n\n");
    print_frames("->", out, first_output ? kPrefaceSize : 0);
    first_output = false;
    tcp->send(out.data(), out.size());
    while (tcp->has_pending()) tcp->flush();
  };

  h2.start();
  h2.ping({'C', '1', '.', '1', '6', 0, 0, 0});
  const hpack::HeaderList request = {{":method", "GET"},
                                     {":scheme", "http"},
                                     {":path", path},
                                     {":authority", host + ":" + std::to_string(port)},
                                     {"user-agent", "wr-http2 C1.17"}};
  Bytes block;
  hpack::Encoder().encode(request, block);
  for (const auto& h : request) std::printf("     %s: %s\n", h.name.c_str(), h.value.c_str());
  const uint32_t stream = h2.open_stream();
  h2.send_headers(stream, block, true);
  flush();

  loop.watch_readable(tcp->fd(), [&] {
    uint8_t buf[16384];
    for (;;) {
      long n = tcp->recv(buf, sizeof buf);
      if (n == TcpConnection::kWouldBlock) break;
      if (n <= 0) {
        std::printf("the server closed the connection\n");
        loop.stop();
        return;
      }
      h2.receive(buf, size_t(n));
      flush();
      if (h2.closed()) {
        std::printf("connection error: %s (%s)\n", error_name(h2.error()), h2.error_text().c_str());
        loop.stop();
        return;
      }
      if (response_done && ping_done) {
        h2.goaway(Error::no_error);
        flush();
        std::printf("response body: %s", body.c_str());
        status = 0;
        loop.stop();
        return;
      }
    }
  });
  loop.add_timer(5000, [&] {
    std::printf("no complete answer within 5 s\n");
    loop.stop();
  });
  loop.run();
  return status;
}
