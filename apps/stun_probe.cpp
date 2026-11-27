// stun_probe — Step 2: send ONE raw STUN Binding Request and hex-dump the reply.
//
//   ./build/stun_probe                          (defaults to stun.l.google.com:19302)
//   ./build/stun_probe stun.cloudflare.com 3478
//
// No parsing yet — the goal is to SEE the bytes. Step 3 decodes them.
//
// ---------------------------------------------------------------------------
// Why STUN exists
// ---------------------------------------------------------------------------
// Your laptop has a private address (e.g. 192.168.1.10). Your router rewrites
// it to a public address (e.g. 49.36.x.x:61234) on the way out — that's NAT.
// Your laptop cannot see that public address. So it asks a server on the
// internet: "what address did my packet come FROM?" That's a STUN Binding
// Request. In WebRTC that answer becomes a "srflx" (server-reflexive) ICE
// candidate that you hand to the other peer.
//
// ---------------------------------------------------------------------------
// The STUN header — RFC 8489 §5. Every STUN message starts with these 20 bytes:
// ---------------------------------------------------------------------------
//
//    0                   1                   2                   3
//    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |0 0|     STUN Message Type     |         Message Length        |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |                         Magic Cookie                          |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |                                                               |
//   |                     Transaction ID (96 bits)                  |
//   |                                                               |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
//   Message Type   0x0001 = Binding Request, 0x0101 = Binding Success Response
//   Message Length bytes of attributes AFTER the 20-byte header (0 for our request)
//   Magic Cookie   always 0x2112A442 — marks this as modern STUN, and is used
//                  to XOR-obfuscate addresses (you'll see why in Step 3)
//   Transaction ID 12 random bytes. The server copies it into the reply, so we
//                  can match replies to requests (UDP may reorder or duplicate).
//
// Notice the first two bits are always 00. RTP starts with 10, DTLS with
// 0x14–0x17. That's how one UDP port can carry STUN + DTLS + RTP (Phase 3).

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>

#include "core/bytes.h"
#include "core/loop.h"
#include "core/socket.h"

using namespace wr;

// Print a packet as rows of 4 bytes — STUN is 32-bit aligned, so each row
// lines up with one row of the RFC diagram above.
static void hex_dump(const uint8_t* d, size_t n) {
  static const char* header_labels[] = {
      "type | length", "magic cookie", "transaction id", "transaction id", "transaction id",
  };
  for (size_t off = 0; off < n; off += 4) {
    std::printf("  %04zx:  ", off);
    for (size_t i = off; i < off + 4; i++) {
      if (i < n)
        std::printf("%02x ", d[i]);
      else
        std::printf("   ");
    }
    size_t row = off / 4;
    if (row < 5)
      std::printf("   <- %s", header_labels[row]);
    else if (row == 5)
      std::printf("   <- attributes start here (Step 3 parses them)");
    std::printf("\n");
  }
}

int main(int argc, char** argv) {
  std::string host = argc > 1 ? argv[1] : "stun.l.google.com";
  uint16_t port = argc > 2 ? uint16_t(std::atoi(argv[2])) : 19302;

  auto server = SocketAddr::resolve(host, port);
  if (!server) return 1;

  UdpSocket sock;
  if (!sock.bind(0)) return 1;
  std::printf("local socket : %s  (your PRIVATE side)\n", sock.local_addr().to_string().c_str());
  std::printf("stun server  : %s (%s)\n\n", server->to_string().c_str(), host.c_str());

  // ---- Build the 20-byte Binding Request -----------------------------------
  std::random_device rng;
  uint8_t txid[12];
  for (auto& b : txid) b = uint8_t(rng());

  ByteWriter req;
  req.u16(0x0001);      // Binding Request
  req.u16(0);           // length: no attributes
  req.u32(0x2112A442);  // magic cookie
  req.bytes(txid, sizeof txid);

  std::printf("request (%zu bytes):\n", req.size());
  hex_dump(req.data(), req.size());

  // ---- Send, wait for reply, retransmit if lost ----------------------------
  // UDP gives no delivery guarantee, so STUN retransmits on its own
  // (RFC 8489 §6.2.1: start at 500 ms, double each time). We keep it simple:
  // up to 4 tries, 500 ms -> 1 s -> 2 s -> 4 s.
  EventLoop loop;
  int attempt = 0;
  int64_t rto = 500;
  int64_t sent_at = 0;
  bool got_reply = false;

  std::function<void()> send_request = [&] {
    if (got_reply) return;
    if (attempt == 4) {
      std::printf("\nno reply after %d attempts (UDP blocked? wrong host?)\n", attempt);
      loop.stop();
      return;
    }
    attempt++;
    sent_at = EventLoop::now_ms();
    sock.send_to(req.data(), req.size(), *server);
    std::printf("\n-> sent attempt %d, waiting %lld ms\n", attempt, (long long)rto);
    loop.add_timer(rto, send_request);
    rto *= 2;
  };

  loop.watch_readable(sock.fd(), [&] {
    uint8_t buf[1500];
    SocketAddr from;
    long n = sock.recv_from(buf, sizeof buf, from);
    if (n < 0) return;
    got_reply = true;
    std::printf("<- reply from %s after %lld ms (%ld bytes):\n", from.to_string().c_str(),
                (long long)(EventLoop::now_ms() - sent_at), n);
    hex_dump(buf, size_t(n));
    std::printf("\nour transaction id   : %s\n", to_hex(txid, 12).c_str());
    std::printf("reply transaction id : %s\n", to_hex(buf + 8, 12).c_str());
    loop.stop();
  });

  send_request();
  loop.run();
  return got_reply ? 0 : 1;
}
