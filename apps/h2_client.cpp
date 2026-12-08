// h2_client — Step C1.16: an HTTP/2 client over plain TCP ("h2c, prior
// knowledge"): preface, SETTINGS, a PING, one GET; every frame in and out is
// printed, like `nghttp -v`. Then a clean GOAWAY.
//
//   ./build-cmaf/h2_client 127.0.0.1 8080 [/path]     our h2_server
//   nghttpd --no-tls 8081  ...  h2_client 127.0.0.1 8081   nghttp2's own server
//
// The request's header block is built by hand from HPACK's static table (the
// encoder is C1.17):
//   82                        :method GET        (static entry 2)
//   86                        :scheme http       (static entry 6)
//   84 | 04 <len> <path>      :path /            (entry 4) | :path, literal value, not indexed
//   01 <len> <host:port>      :authority, literal value, not indexed (entry 1 is its name)
// A response's header block is printed as bytes; reading it needs HPACK (C1.17).

#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/loop.h"
#include "core/socket.h"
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

// An HPACK "literal header field without indexing" with an indexed name (RFC 7541 §6.2.2),
// value not Huffman-coded: 0000 + 4-bit name index, then 0 + 7-bit length, then the bytes.
void literal(Bytes& block, uint8_t name_index, const std::string& value) {
  block.push_back(name_index);              // index < 15 fits the 4-bit prefix
  block.push_back(uint8_t(value.size()));   // length < 127 fits the 7-bit prefix
  block.insert(block.end(), value.begin(), value.end());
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
  if (path.size() > 100) return 2;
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
  ev.on_headers = [&](uint32_t, const Bytes&, bool end) { response_done = response_done || end; };
  ev.on_ping_ack = [&](const std::array<uint8_t, 8>&) { ping_done = true; };
  Connection h2(Role::client, ev);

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
  Bytes block = {0x82, 0x86};
  if (path == "/") block.push_back(0x84);
  else literal(block, 4, path);
  literal(block, 1, host + ":" + std::to_string(port));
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
