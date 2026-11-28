// stun_server — Step 4: your own STUN server (RFC 8489 §6.3).
//
//   ./build/stun_server            (listens on UDP 3478, the standard STUN port)
//   ./build/stun_probe 127.0.0.1 3478
//
// A STUN server's whole job is one sentence:
//   "Tell the sender which IP:port its packet arrived FROM."
//
// recvfrom() already gives us that address — it's in the IP/UDP headers of the
// datagram, which the NAT rewrote on the way. We just copy it into a
// XOR-MAPPED-ADDRESS attribute and send it back. That's it. Google's server
// does exactly this, at scale.
//
// The server is STATELESS: it remembers nothing between packets. That's why a
// STUN server is cheap to run, while a TURN server (Step 11) is not.
//
// ---------------------------------------------------------------------------
// Message type bits (RFC 8489 §5) — why request=0x0001 and success=0x0101:
//
//   The 14-bit type is a METHOD (Binding = 1, TURN Allocate = 3, ...) and a
//   2-bit CLASS interleaved at bit positions 4 and 8:
//
//     class  C1 C0   type for Binding
//     request     00   0x0001
//     indication  01   0x0011   (no response expected)
//     success     10   0x0101
//     error       11   0x0111
//
//   So "success response to Binding" = Binding method with class bits 10.
// ---------------------------------------------------------------------------

#include <cstdio>
#include <cstdlib>

#include "core/loop.h"
#include "core/socket.h"
#include "stun/message.h"

using namespace wr;

int main(int argc, char** argv) {
  uint16_t port = argc > 1 ? uint16_t(std::atoi(argv[1])) : 3478;
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // flush each line, even when piped to a file

  UdpSocket sock;
  if (!sock.bind(port)) return 1;
  std::printf("STUN server listening on %s\n", sock.local_addr().to_string().c_str());

  EventLoop loop;
  loop.watch_readable(sock.fd(), [&] {
    uint8_t buf[1500];
    SocketAddr from;
    long n;
    while ((n = sock.recv_from(buf, sizeof buf, from)) >= 0) {
      auto req = stun::parse(buf, size_t(n));
      if (!req) {
        std::printf("  ignored %ld bytes from %s (not STUN)\n", n, from.to_string().c_str());
        continue;
      }
      if (req->type != stun::kBindingRequest) {
        std::printf("  ignored STUN type 0x%04x from %s\n", req->type, from.to_string().c_str());
        continue;
      }

      // Step 6: a request with a BAD fingerprint is silently discarded
      // (RFC 8489 §7.3: it's corrupted, or not STUN at all). If the request
      // carried a fingerprint, we add one to our response as well.
      stun::Fingerprint fp = stun::check_fingerprint(buf, size_t(n));
      if (fp == stun::Fingerprint::Invalid) {
        std::printf("  dropped request from %s: INVALID fingerprint\n", from.to_string().c_str());
        continue;
      }
      bool with_fp = fp == stun::Fingerprint::Valid;

      // The answer: the source address of the packet we just received.
      stun::Address seen{4, from.ip(), from.port()};

      stun::Message resp;
      resp.type = stun::kBindingSuccess;
      resp.txid = req->txid;  // MUST echo the request's transaction id
      resp.attrs.push_back(stun::make_xor_address(seen, req->txid));
      resp.attrs.push_back(stun::make_software("wr-stun step4"));  // 13 bytes -> 3 padding bytes

      Bytes out = stun::serialize(resp, with_fp);
      sock.send_to(out.data(), out.size(), from);
      std::printf("  Binding Request from %-21s -> told it: \"you are %s\"%s\n",
                  from.to_string().c_str(), seen.to_string().c_str(),
                  with_fp ? "  [fingerprint ok, replied with fingerprint]" : "");
    }
  });

  loop.run();
  return 0;
}
