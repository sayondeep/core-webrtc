// udp_echo — the smallest possible "real-time" network program.
//
//   ./build/udp_echo server 9000
//   ./build/udp_echo client 127.0.0.1 9000
//
// The client sends "ping N" every second and measures the round-trip time (RTT).
// RTT is the most important number in real-time media: WebRTC measures it
// constantly (via STUN checks and RTCP) to decide how long to wait for a
// retransmission and how big the jitter buffer should be.
//
// Things to try:
//   - Watch it in Wireshark: filter `udp.port == 9000`. Each ping is ONE datagram;
//     there's no handshake, no ACK — that's UDP.
//   - Kill the server while the client runs. The client never "notices" a
//     disconnect: UDP has no connection. (That's why ICE sends consent checks.)
//   - Run the server on another machine on your LAN and compare RTT.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "core/loop.h"
#include "core/socket.h"

using namespace wr;

static int run_server(uint16_t port) {
  EventLoop loop;
  UdpSocket sock;
  if (!sock.bind(port)) return 1;
  std::printf("echo server listening on %s\n", sock.local_addr().to_string().c_str());

  loop.watch_readable(sock.fd(), [&] {
    uint8_t buf[1500];  // 1500 = typical Ethernet MTU; WebRTC keeps packets under ~1200
    SocketAddr from;
    long n;
    // Drain everything that's queued: poll() said "readable", there may be several.
    while ((n = sock.recv_from(buf, sizeof buf, from)) >= 0) {
      std::printf("  <- %ld bytes from %s: \"%.*s\"\n", n, from.to_string().c_str(), int(n), buf);
      sock.send_to(buf, size_t(n), from);  // echo straight back to whoever sent it
    }
  });

  loop.run();
  return 0;
}

static int run_client(const std::string& host, uint16_t port) {
  auto server = SocketAddr::resolve(host, port);
  if (!server) return 1;

  EventLoop loop;
  UdpSocket sock;
  if (!sock.bind(0)) return 1;  // port 0: OS picks an ephemeral port
  std::printf("client bound to %s, sending to %s\n", sock.local_addr().to_string().c_str(),
              server->to_string().c_str());

  int seq = 0;
  const int kCount = 5;
  std::map<int, int64_t> sent_at;  // seq -> send time, to compute RTT

  // Repeating timer: send a ping, then re-arm.
  std::function<void()> send_ping = [&] {
    if (seq == kCount) {
      // Give the last reply a moment, then quit.
      loop.add_timer(500, [&] { loop.stop(); });
      return;
    }
    std::string msg = "ping " + std::to_string(++seq);
    sent_at[seq] = EventLoop::now_ms();
    sock.send_to(reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), *server);
    std::printf("  -> %s\n", msg.c_str());
    loop.add_timer(1000, send_ping);
  };

  loop.watch_readable(sock.fd(), [&] {
    uint8_t buf[1500];
    SocketAddr from;
    long n;
    while ((n = sock.recv_from(buf, sizeof buf, from)) >= 0) {
      std::string reply(reinterpret_cast<char*>(buf), size_t(n));
      int s = std::atoi(reply.c_str() + 5);  // "ping N"
      int64_t rtt = sent_at.count(s) ? EventLoop::now_ms() - sent_at[s] : -1;
      std::printf("  <- \"%s\" rtt=%lld ms\n", reply.c_str(), (long long)rtt);
    }
  });

  send_ping();
  loop.run();
  std::printf("done\n");
  return 0;
}

int main(int argc, char** argv) {
  if (argc >= 3 && std::strcmp(argv[1], "server") == 0) return run_server(uint16_t(std::atoi(argv[2])));
  if (argc >= 4 && std::strcmp(argv[1], "client") == 0)
    return run_client(argv[2], uint16_t(std::atoi(argv[3])));
  std::fprintf(stderr, "usage:\n  %s server <port>\n  %s client <host> <port>\n", argv[0], argv[0]);
  return 2;
}
