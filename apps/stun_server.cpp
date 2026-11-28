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

//
// ---------------------------------------------------------------------------
// --password P  (Step 7) — behave like an ICE agent answering a check
// ---------------------------------------------------------------------------
// In ICE, each peer puts a password in its SDP (a=ice-pwd). A connectivity
// check must carry USERNAME + MESSAGE-INTEGRITY keyed with the RECEIVER's
// password. With --password the server enforces exactly that
// (RFC 8489 §9.1.3, short-term credentials):
//   no USERNAME or no MESSAGE-INTEGRITY -> 400 Bad Request
//   MESSAGE-INTEGRITY doesn't verify    -> 401 Unauthorized
//   valid                               -> success, itself signed with the same key

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/loop.h"
#include "core/socket.h"
#include "stun/message.h"

using namespace wr;

int main(int argc, char** argv) {
  uint16_t port = 3478;
  std::string password;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--password") == 0 && i + 1 < argc)
      password = argv[++i];
    else
      port = uint16_t(std::atoi(argv[i]));
  }
  Bytes key(password.begin(), password.end());
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // flush each line, even when piped to a file

  UdpSocket sock;
  if (!sock.bind(port)) return 1;
  std::printf("STUN server listening on %s%s\n", sock.local_addr().to_string().c_str(),
              password.empty() ? "" : "  [requires USERNAME + MESSAGE-INTEGRITY]");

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

      // Step 7: authenticate the request when a password is configured.
      if (!password.empty()) {
        const stun::Attribute* user = req->find(stun::kAttrUsername);
        stun::Integrity in = stun::check_integrity(buf, size_t(n), key);
        int err = 0;
        const char* why = "";
        if (!user || in == stun::Integrity::Absent) {
          err = 400, why = "Bad Request";
        } else if (in == stun::Integrity::Invalid) {
          err = 401, why = "Unauthorized";
        }
        if (err) {
          stun::Message e;
          e.type = stun::kBindingError;
          e.txid = req->txid;
          e.attrs.push_back(stun::make_error_code(err, why));
          // Error replies are NOT signed: we couldn't verify the sender's key.
          Bytes out = stun::serialize(e, {nullptr, with_fp});
          sock.send_to(out.data(), out.size(), from);
          std::printf("  rejected request from %-21s -> %d %s\n", from.to_string().c_str(), err, why);
          continue;
        }
        std::printf("  authenticated USERNAME \"%.*s\"\n", int(user->value.size()),
                    reinterpret_cast<const char*>(user->value.data()));
      }

      // The answer: the source address of the packet we just received.
      stun::Address seen{4, from.ip(), from.port()};

      stun::Message resp;
      resp.type = stun::kBindingSuccess;
      resp.txid = req->txid;  // MUST echo the request's transaction id
      resp.attrs.push_back(stun::make_xor_address(seen, req->txid));
      resp.attrs.push_back(stun::make_software("wr-stun step4"));  // 13 bytes -> 3 padding bytes

      // Sign the success with the same key, so the client knows it's genuine.
      Bytes out = stun::serialize(resp, {password.empty() ? nullptr : &key, with_fp});
      sock.send_to(out.data(), out.size(), from);
      std::printf("  Binding Request from %-21s -> told it: \"you are %s\"%s\n",
                  from.to_string().c_str(), seen.to_string().c_str(),
                  with_fp ? "  [fingerprint ok, replied with fingerprint]" : "");
    }
  });

  loop.run();
  return 0;
}
