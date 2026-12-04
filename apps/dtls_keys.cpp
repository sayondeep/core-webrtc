// dtls_keys — Step 21: one DTLS handshake over a real UDP socket, then the
// SRTP keys it produced. Made to be checked against an INDEPENDENT
// implementation: OpenSSL can run the other end and print the same 60 bytes
// (its own PRF, its own handshake code — nothing shared with us).
//
//   ./build/dtls_keys client <host> <port> <peer fingerprint>   we send ClientHello
//   ./build/dtls_keys server <port> <peer fingerprint>          we wait for one
//
// <peer fingerprint>: the SHA-256 of the other end's certificate, as
// "AB:CD:..." or as OpenSSL prints it ("sha256 Fingerprint=AB:CD:...").
//
// With OpenSSL (checked with 3.5 from Homebrew; macOS's own /usr/bin/openssl
// is LibreSSL, which has the same options but was not tried):
//
//   openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
//       -keyout key.pem -out cert.pem -days 30 -subj /CN=openssl
//   openssl x509 -in cert.pem -noout -fingerprint -sha256
//
//   # OpenSSL is the server, we are the client
//   openssl s_server -dtls1_2 -accept 4444 -cert cert.pem -key key.pem -verify 1 \
//       -use_srtp SRTP_AES128_CM_SHA1_80 -keymatexport EXTRACTOR-dtls_srtp -keymatexportlen 60
//   ./build/dtls_keys client 127.0.0.1 4444 <fingerprint>
//
//   # we are the server, OpenSSL is the client
//   ./build/dtls_keys server 4444 <fingerprint>
//   openssl s_client -dtls1_2 -connect 127.0.0.1:4444 -cert cert.pem -key key.pem \
//       -use_srtp SRTP_AES128_CM_SHA1_80 -keymatexport EXTRACTOR-dtls_srtp -keymatexportlen 60
//
// OpenSSL prints "Keying material: ..." — the same 120 hex digits as our
// "all 60 bytes" line. It also prints a verify error for our certificate:
// nobody signed it but itself, which is expected (WebRTC trusts the
// fingerprint, not a signer).

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "core/bytes.h"
#include "core/loop.h"
#include "core/socket.h"
#include "crypto/sha256.h"
#include "dtls/certificate.h"
#include "dtls/transport.h"

using namespace wr;

// "sha256 Fingerprint=AB:CD:..." or "AB:CD:..." or "abcd..." -> 32 bytes.
static bool parse_fingerprint(const std::string& text, Sha256::Digest& out) {
  std::string s = text;
  size_t eq = s.find('=');
  if (eq != std::string::npos) s = s.substr(eq + 1);
  std::string digits;
  for (char c : s)
    if (std::isxdigit(static_cast<unsigned char>(c))) digits += c;
  if (digits.size() != 64) return false;
  for (size_t i = 0; i < 32; i++) out[i] = uint8_t(std::stoi(digits.substr(2 * i, 2), nullptr, 16));
  return true;
}

static void usage() {
  std::printf("usage: dtls_keys client <host> <port> <peer fingerprint>\n"
              "       dtls_keys server <port> <peer fingerprint>\n");
}

int main(int argc, char** argv) {
  if (argc < 4) return usage(), 1;
  const std::string mode = argv[1];
  const bool client = mode == "client";
  if (!client && mode != "server") return usage(), 1;
  if (client && argc < 5) return usage(), 1;

  Sha256::Digest peer_fp;
  if (!parse_fingerprint(argv[client ? 4 : 3], peer_fp)) {
    std::printf("cannot read the fingerprint: 32 bytes in hex expected\n");
    return 1;
  }

  // The other end's address: given (client), or learnt from the first datagram (server).
  SocketAddr peer;
  if (client) {
    auto a = SocketAddr::resolve(argv[2], uint16_t(std::atoi(argv[3])));
    if (!a) {
      std::printf("cannot resolve %s\n", argv[2]);
      return 1;
    }
    peer = *a;
  }
  UdpSocket sock;
  if (!sock.bind(client ? 0 : uint16_t(std::atoi(argv[2])))) {
    std::printf("cannot bind the UDP socket\n");
    return 1;
  }

  std::string error;
  auto cert = dtls::Certificate::generate({}, &error);
  if (!cert) {
    std::printf("no certificate: %s\n", error.c_str());
    return 1;
  }
  std::printf("our fingerprint: %s\n", cert->fingerprint_text().c_str());

  EventLoop loop;
  dtls::Transport::Config config;
  config.role = client ? dtls::Role::Client : dtls::Role::Server;
  config.certificate = cert;
  config.remote_fingerprint = peer_fp;
  dtls::Transport dtls(loop, config);
  dtls.on_log = [](const std::string& s) { std::printf("%s\n", s.c_str()); };
  dtls.send_packet = [&](const uint8_t* d, size_t n) { return peer.valid() && sock.send_to(d, n, peer) == long(n); };

  int exit_code = 1;
  dtls.on_state = [&](dtls::State s) {
    if (s == dtls::State::Failed) {
      std::printf("FAILED: %s\n", dtls.error().c_str());
      loop.stop();
    }
    if (s != dtls::State::Connected) return;
    const dtls::SrtpKeys& k = dtls.srtp_keys();
    auto h = [](const Bytes& b) { return to_hex(b.data(), b.size()); };
    std::printf("\nSRTP keys (RFC 5764 §4.2), profile 0x%04x:\n", k.profile);
    std::printf("  client key   %s\n  server key   %s\n  client salt  %s\n  server salt  %s\n",
                h(k.client.key).c_str(), h(k.server.key).c_str(), h(k.client.salt).c_str(), h(k.server.salt).c_str());
    std::string all = h(k.client.key) + h(k.server.key) + h(k.client.salt) + h(k.server.salt);
    for (char& c : all) c = char(std::toupper(static_cast<unsigned char>(c)));  // OpenSSL prints upper case
    std::printf("  all 60 bytes %s\n", all.c_str());
    std::printf("  we send with the %s half\n", dtls::role_name(dtls.role()));
    exit_code = 0;
    // Tell the peer we are done, then give the alert a moment to leave.
    dtls.close();
    loop.add_timer(100, [&] { loop.stop(); });
  };

  loop.watch_readable(sock.fd(), [&] {
    uint8_t buf[2048];
    SocketAddr from;
    long n = sock.recv_from(buf, sizeof buf, from);
    if (n <= 0) return;
    if (!peer.valid()) {
      peer = from;  // server: the first datagram tells us who the client is
      dtls.start(peer.to_string());
    }
    if (from != peer) return;  // one peer only
    dtls.receive(buf, size_t(n));
  });

  if (client) {
    std::printf("handshake with %s ...\n", peer.to_string().c_str());
    dtls.start(peer.to_string());
  } else {
    std::printf("waiting for a ClientHello on UDP port %u ...\n", sock.local_addr().port());
  }
  loop.add_timer(20000, [&] {
    std::printf("no handshake within 20 s\n");
    loop.stop();
  });
  loop.run();
  return exit_code;
}
