// stun_probe — send ONE STUN Binding Request, dump the reply, decode it.
//
//   ./build/stun_probe                          (defaults to stun.l.google.com:19302)
//   ./build/stun_probe stun.cloudflare.com 3478
//
// Step 2: build the request by hand, hex-dump the reply.
// Step 3: parse the reply (stun/message.cpp) and print our PUBLIC address.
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
#include <cstring>
#include <random>
#include <string>

#include "core/bytes.h"
#include "core/loop.h"
#include "core/socket.h"
#include "stun/message.h"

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
      std::printf("   <- attributes start here");
    std::printf("\n");
  }
}

// Step 3: decode the reply and explain it.
static void print_decoded(const uint8_t* buf, size_t n, const stun::TransactionId& txid,
                          const Bytes* key) {
  auto msg = stun::parse(buf, n);
  if (!msg) {
    std::printf("\nnot a valid STUN message\n");
    return;
  }
  if (msg->txid != txid) {
    std::printf("\ntransaction id mismatch — not a reply to OUR request, ignoring\n");
    return;
  }
  std::printf("\ndecoded:\n  type 0x%04x %s\n", msg->type,
              msg->type == stun::kBindingSuccess ? "(Binding Success Response)"
              : msg->type == stun::kBindingError ? "(Binding Error Response)"
                                                 : "");

  for (auto& a : msg->attrs) {
    std::printf("  attr 0x%04x %-20s len %2zu  ", a.type, stun::attr_name(a.type), a.value.size());
    if (a.type == stun::kAttrXorMappedAddress) {
      if (auto addr = stun::decode_xor_address(a, msg->txid))
        std::printf("raw %s -> %s", to_hex(a.value.data(), a.value.size()).c_str(),
                    addr->to_string().c_str());
    } else if (a.type == stun::kAttrMappedAddress || a.type == 0x802B || a.type == 0x802C) {
      if (auto addr = stun::decode_plain_address(a)) std::printf("%s", addr->to_string().c_str());
    } else if (a.type == stun::kAttrSoftware || a.type == stun::kAttrUsername) {
      std::printf("\"%.*s\"", int(a.value.size()), reinterpret_cast<const char*>(a.value.data()));
    } else if (a.type == stun::kAttrErrorCode) {
      std::string reason;
      if (auto code = stun::decode_error_code(a, &reason)) std::printf("%d %s", *code, reason.c_str());
    } else {
      std::printf("%s", to_hex(a.value.data(), a.value.size()).c_str());
    }
    std::printf("\n");
  }

  // Step 6: verify FINGERPRINT (if the server sent one).
  switch (stun::check_fingerprint(buf, n)) {
    case stun::Fingerprint::Absent: std::printf("\nfingerprint: not present\n"); break;
    case stun::Fingerprint::Valid: std::printf("\nfingerprint: VALID (CRC32 ^ 0x5354554E matches)\n"); break;
    case stun::Fingerprint::Invalid: std::printf("\nfingerprint: INVALID — corrupted or not STUN\n"); break;
  }

  // Step 7: verify MESSAGE-INTEGRITY with our password.
  if (key) {
    switch (stun::check_integrity(buf, n, *key)) {
      case stun::Integrity::Absent: std::printf("integrity  : not present (unsigned reply)\n"); break;
      case stun::Integrity::Valid: std::printf("integrity  : VALID — reply came from someone who knows the password\n"); break;
      case stun::Integrity::Invalid: std::printf("integrity  : INVALID — forged or wrong password\n"); break;
    }
  }

  if (auto* x = msg->find(stun::kAttrXorMappedAddress)) {
    if (auto addr = stun::decode_xor_address(*x, msg->txid))
      std::printf("\n>>> Your public address (srflx candidate): %s\n", addr->to_string().c_str());
  }
}

// Step 9: the same function runs on macOS (called from main) and on the ESP32
// (called from app_main after Wi-Fi is up) — the portability proof.
int stun_probe_main(int argc, char** argv) {
  // Usage: stun_probe [host] [port] [--no-fp] [--user U --pass P]
  std::string host = "stun.l.google.com";
  uint16_t port = 19302;
  bool fingerprint = true;  // Step 6: send FINGERPRINT by default
  std::string user, pass;   // Step 7: sign like an ICE connectivity check
  int pos = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--no-fp") == 0)
      fingerprint = false;
    else if (std::strcmp(argv[i], "--user") == 0 && i + 1 < argc)
      user = argv[++i];
    else if (std::strcmp(argv[i], "--pass") == 0 && i + 1 < argc)
      pass = argv[++i];
    else if (pos++ == 0)
      host = argv[i];
    else
      port = uint16_t(std::atoi(argv[i]));
  }

  auto server = SocketAddr::resolve(host, port);
  if (!server) return 1;

  UdpSocket sock;
  if (!sock.bind(0)) return 1;
  std::printf("local socket : %s  (your PRIVATE side)\n", sock.local_addr().to_string().c_str());
  std::printf("stun server  : %s (%s)\n\n", server->to_string().c_str(), host.c_str());

  // ---- Build the 20-byte Binding Request -----------------------------------
  // (Step 2 wrote these bytes inline; now stun/message.cpp does it.)
  stun::TransactionId txid = stun::random_txid();
  Bytes key(pass.begin(), pass.end());
  const Bytes* keyp = pass.empty() ? nullptr : &key;

  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = txid;
  if (!user.empty()) m.attrs.push_back(stun::make_username(user));  // Step 7
  // Order: [USERNAME] [MESSAGE-INTEGRITY] [FINGERPRINT]
  Bytes req = stun::serialize(m, {keyp, fingerprint});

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
    print_decoded(buf, size_t(n), txid, keyp);
    loop.stop();
  });

  send_request();
  loop.run();
  return got_reply ? 0 : 1;
}

#ifndef ESP_PLATFORM
int main(int argc, char** argv) { return stun_probe_main(argc, argv); }
#endif
