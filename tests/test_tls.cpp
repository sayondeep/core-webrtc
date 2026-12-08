// Step C1.19a — TLS sessions (src/tls/session.h), a client and a server in
// memory: TLS 1.3 with mutual certificates and ALPN, every way a handshake must
// fail and how it says so, and HTTP/2 over it.

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <string>

#include "core/base64.h"
#include "core/bytes.h"
#include "crypto/sha256.h"
#include "http2/client.h"
#include "http2/connection.h"
#include "http2/hpack.h"
#include "test.h"
#include "tls/session.h"
#include "mbedtls/x509.h"

#include <chrono>

#ifdef ESP_PLATFORM
#include <sys/time.h>

#include "esp_heap_caps.h"
#endif

using namespace wr;
using namespace wr::tls;

namespace {

#include "tls_test_certs.inc"

Bytes b(const uint8_t* p, size_t n) { return Bytes(p, p + n); }
#define DER(x) b(x, sizeof x)

// Certificate dates are checked against the clock. A P4 in a unit test has no
// network time: give it one (the tests' certificates are valid 2025-2045).
void clock_for_tests() {
#ifdef ESP_PLATFORM
  if (std::time(nullptr) < 1577836800) {
    timeval tv{1765180800, 0};  // 2025-12-08
    settimeofday(&tv, nullptr);
  }
#endif
}

int64_t now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

size_t free_bytes(bool internal) {
#ifdef ESP_PLATFORM
  return heap_caps_get_free_size(internal ? MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT : MALLOC_CAP_SPIRAM);
#else
  (void)internal;
  return 0;
#endif
}

Identity client_identity(bool with_intermediate = true) {
  Identity id;
  id.certificate = DER(kClientCert);
  if (with_intermediate) id.intermediates.push_back(DER(kEcIntermediateCert));
  id.key.der = DER(kClientKey);
  return id;
}

Config client_config() {
  Config c;
  c.role = Role::client;
  c.server_name = "ingest.test";
  c.trust_roots = {DER(kEcRootCert)};
  c.identity = client_identity();
  c.alpn = {"h2"};
  return c;
}

Config server_config(ClientAuth auth = ClientAuth::required) {
  Config c;
  c.role = Role::server;
  c.identity = Identity{DER(kEcServerCert), {}, {DER(kEcServerKey), 0}};
  c.trust_roots = {DER(kEcRootCert)};  // for client certificates
  c.client_auth = auth;
  c.alpn = {"h2"};
  return c;
}

struct End {
  std::string log;
  Bytes data;
  bool connected = false, closed = false;
  Failure failure = Failure::protocol;
  bool failed = false;
  std::string why;
  Session s;
  explicit End(Config c) : s(std::move(c), events()) {}
  Session::Events events() {
    Session::Events e;
    e.on_connected = [this](const Peer& p) {
      connected = true;
      log += "connected " + p.version + " " + p.alpn + " | ";
    };
    e.on_data = [this](const uint8_t* d, size_t n) { data.insert(data.end(), d, d + n); };
    e.on_failed = [this](Failure f, const std::string& w) {
      failed = true;
      failure = f;
      why = w;
      log += std::string("failed ") + failure_name(f) + " | ";
    };
    e.on_closed = [this] { closed = true; };
    return e;
  }
};

struct Pair {
  End client, server;
  size_t largest_record = 0;
  Pair(Config c, Config s) : client(std::move(c)), server(std::move(s)) {
    clock_for_tests();
    std::string error;
    CHECK(server.s.start(&error));
    CHECK(client.s.start(&error));
    CHECK_EQ(error, "");
    pump();
  }
  // Each side's output to the other, `piece` bytes at a time (records split anywhere).
  void pump(size_t piece = 0) {
    for (int i = 0; i < 100 && (client.s.has_output() || server.s.has_output()); i++) {
      Bytes a = client.s.take_output(), z = server.s.take_output();
      measure(a);
      deliver(server.s, a, piece);
      deliver(client.s, z, piece);
    }
  }
  static void deliver(Session& to, const Bytes& bytes, size_t piece) {
    if (!piece) piece = bytes.size() ? bytes.size() : 1;
    for (size_t at = 0; at < bytes.size(); at += piece) to.receive(bytes.data() + at, std::min(piece, bytes.size() - at));
  }
  // The client's records: 5-byte header (type, version, length).
  void measure(const Bytes& bytes) {
    for (size_t at = 0; at + 5 <= bytes.size();) {
      const size_t len = size_t(bytes[at + 3]) << 8 | bytes[at + 4];
      largest_record = std::max(largest_record, len);
      at += 5 + len;
    }
  }
};

}  // namespace

TEST(tls_mutual_handshake_agrees_on_tls13_and_h2_and_shows_both_certificates) {
  Pair p(client_config(), server_config());
  CHECK(p.client.connected && p.server.connected);
  CHECK_EQ(p.client.log, "connected TLSv1.3 h2 | ");
  CHECK_EQ(p.server.log, "connected TLSv1.3 h2 | ");
  // Who is who: the client saw the server's name, the server saw the camera — and its
  // fingerprint, SHA-256 of the certificate's DER (Matter's TLS certificate fingerprint).
  CHECK(p.client.s.peer().subject.find("CN=ingest.test") != std::string::npos);
  CHECK(p.server.s.peer().has_certificate);
  CHECK(p.server.s.peer().subject.find("CN=camera-1") != std::string::npos);
  Sha256::Digest d;
  Sha256::hash(kClientCert, sizeof kClientCert, d);
  CHECK(p.server.s.peer().fingerprint == d);
  CHECK(p.client.s.peer().cipher_suite.find("AES-128-GCM") != std::string::npos);

  // Data both ways; 20 000 bytes leave in records of at most 4 KB of data.
  Bytes big(20000);
  for (size_t i = 0; i < big.size(); i++) big[i] = uint8_t(i * 7);
  p.largest_record = 0;
  CHECK(p.client.s.write(big.data(), big.size()));
  p.pump();
  CHECK(p.server.data == big);
  CHECK(p.largest_record <= 4096 + 256);  // 4 KB of data + the record's tag and type byte
  CHECK(p.largest_record > 4096);
  const std::string answer = "201 Created";
  p.server.s.write(reinterpret_cast<const uint8_t*>(answer.data()), answer.size());
  p.pump();
  CHECK_EQ(std::string(p.client.data.begin(), p.client.data.end()), answer);
  // close_notify: the server learns no more data comes.
  p.client.s.close();
  p.pump();
  CHECK(p.server.closed);
}

TEST(tls_rsa_server_like_push_av_server_and_bytes_split_anywhere) {
  Config c = client_config();
  c.trust_roots = {DER(kRsaRootCert)};
  Config s = server_config();
  s.identity = Identity{DER(kRsaServerCert), {}, {DER(kRsaServerKey), 0}};
  {
    Pair p(c, s);
    CHECK(p.client.connected && p.server.connected);
    CHECK(p.server.s.peer().has_certificate);
  }
  // The same, every record split into 1-byte pieces and the request written before start.
  clock_for_tests();
  End cl(c), sv(s);
  const std::string early = "PRI * HTTP/2.0";
  cl.s.write(reinterpret_cast<const uint8_t*>(early.data()), early.size());
  CHECK(sv.s.start());
  CHECK(cl.s.start());
  for (int i = 0; i < 100 && (cl.s.has_output() || sv.s.has_output()); i++) {
    Bytes a = cl.s.take_output(), z = sv.s.take_output();
    for (uint8_t x : a) sv.s.receive(&x, 1);
    for (uint8_t x : z) cl.s.receive(&x, 1);
  }
  CHECK(cl.connected && sv.connected);
  CHECK_EQ(std::string(sv.data.begin(), sv.data.end()), early);
}

TEST(tls_the_server_is_always_checked) {
  // Signed by a root we do not trust.
  {
    Config c = client_config();
    c.trust_roots = {DER(kOtherRootCert)};
    Pair p(c, server_config());
    CHECK(p.client.failed && !p.client.connected);
    CHECK(p.client.failure == Failure::certificate);
    CHECK_EQ(p.client.why, "the server's certificate: not signed by a root we trust");
    CHECK(p.server.failed);  // the client's alert
  }
  // Issued for another name.
  {
    Config c = client_config();
    c.server_name = "other.test";
    Pair p(c, server_config());
    CHECK(p.client.failure == Failure::certificate);
    CHECK_EQ(p.client.why, "the server's certificate: issued for another name");
    CHECK(p.server.why.find("the client stopped the handshake") == 0);
  }
  // Expired.
  {
    Config s = server_config();
    s.identity = Identity{DER(kExpiredServerCert), {}, {DER(kExpiredServerKey), 0}};
    Pair p(client_config(), s);
    CHECK(p.client.failure == Failure::certificate);
    CHECK_EQ(p.client.why, "the server's certificate: expired");
  }
  // An IP address as the name: checked against the certificate's IP entry.
  {
    Config c = client_config();
    c.server_name = "127.0.0.1";
    Pair p(c, server_config());
    CHECK(p.client.connected);
  }
  // No way to connect without checking: no roots, or no name, is a configuration error.
  {
    Config c = client_config();
    c.trust_roots.clear();
    End e(c);
    std::string why;
    CHECK(!e.s.start(&why));
    CHECK_EQ(why, "no trust roots: the server could not be checked");
    Config n = client_config();
    n.server_name.clear();
    End f(n);
    CHECK(!f.s.start(&why));
    CHECK_EQ(why, "no server name: the server's certificate could not be checked");
    Config k = client_config();
    k.identity->key.der = Bytes(40, 1);
    End g(k);
    CHECK(!g.s.start(&why));
    CHECK(why.find("our private key is not usable") == 0);
  }
}

TEST(tls_client_certificates_required_optional_and_checked) {
  // Required, and the client has none: the server stops it. The client had already
  // finished (TLS 1.3: its Finished is its last flight) — it learns afterwards. An mbedTLS
  // server sends that refusal under its HANDSHAKE keys (it switches to the application
  // keys only after the client's Finished), while the client already reads with the
  // application keys: the alert arrives as an undecryptable record, not as
  // certificate_required. Against an OpenSSL server it reads as the alert — see the
  // C1.19a interop checks. Our receiver therefore asks OPTIONALLY and answers 403: a
  // reason the device can read.
  {
    Config c = client_config();
    c.identity.reset();
    Pair p(c, server_config(ClientAuth::required));
    CHECK(p.server.failed && p.server.failure == Failure::no_certificate);
    CHECK_EQ(p.server.why, "a client certificate is required, and none was sent");
    CHECK_EQ(p.client.log, "connected TLSv1.3 h2 | failed no_certificate | ");
    CHECK(p.client.why.find("we sent no certificate — most likely it requires one") != std::string::npos);
  }
  // Optional: a client without one goes on; the server can tell (an HTTP 403 is then its choice).
  {
    Config c = client_config();
    c.identity.reset();
    Pair p(c, server_config(ClientAuth::optional));
    CHECK(p.client.connected && p.server.connected);
    CHECK(!p.server.s.peer().has_certificate);
  }
  // Optional, but the certificate shown does not check out: refused all the same.
  {
    Config c = client_config();
    c.identity = Identity{DER(kOtherClientCert), {}, {DER(kOtherClientKey), 0}};
    Pair p(c, server_config(ClientAuth::optional));
    CHECK(p.server.failed && p.server.failure == Failure::certificate);
    CHECK_EQ(p.server.why, "the client's certificate: not signed by a root we trust");
    CHECK(p.client.failed && p.client.failure == Failure::certificate);
    CHECK(p.client.why.find("most likely it did not accept our certificate") != std::string::npos);
  }
  // The client's chain needs its intermediate: without it the root is out of reach.
  {
    Config c = client_config();
    c.identity = client_identity(false);
    Pair p(c, server_config(ClientAuth::required));
    CHECK(p.server.failure == Failure::certificate);
    CHECK_EQ(p.server.why, "the client's certificate: not signed by a root we trust");
  }
}

TEST(tls_versions_and_alpn_must_be_agreed) {
  // A TLS 1.2-only server and our default (1.3 only, as Matter requires). A 1.3-only
  // ClientHello offers only TLS 1.3 cipher suites: the 1.2 server finds no suite it
  // knows and answers handshake_failure — not protocol_version.
  {
    Config s = server_config();
    s.min_version = s.max_version = Version::tls1_2;
    Pair p(client_config(), s);
    CHECK(p.client.failed && !p.client.connected);
    CHECK(p.client.why.find("handshake_failure") != std::string::npos);
    CHECK(p.server.failed);
    CHECK(p.server.why.find("nothing in common") != std::string::npos);
  }
  // Opened to 1.2 (a generic deployment): ECDHE + AES-GCM.
  {
    Config c = client_config();
    c.min_version = Version::tls1_2;
    Config s = server_config();
    s.min_version = s.max_version = Version::tls1_2;
    Pair p(c, s);
    CHECK_EQ(p.client.log, "connected TLSv1.2 h2 | ");
    CHECK(p.client.s.peer().cipher_suite.find("ECDHE") != std::string::npos);
  }
  // The server speaks only http/1.1: no protocol in common.
  {
    Config s = server_config();
    s.alpn = {"http/1.1"};
    Pair p(client_config(), s);
    CHECK(p.client.failed && p.client.failure == Failure::alpn);
    CHECK(p.server.failed && p.server.failure == Failure::alpn);
  }
  // The server ignores ALPN: we asked for h2 and got no answer — nothing to speak.
  {
    Config s = server_config();
    s.alpn.clear();
    Pair p(client_config(), s);
    CHECK(!p.client.connected && p.client.failure == Failure::alpn);
  }
}

TEST(tls_describes_certificate_problems_and_reads_pem) {
  CHECK_EQ(describe_verify_flags(MBEDTLS_X509_BADCERT_FUTURE, 0), "not valid yet — the clock is not set");
  CHECK_EQ(describe_verify_flags(MBEDTLS_X509_BADCERT_FUTURE, 1765180800), "not valid yet");
  CHECK_EQ(describe_verify_flags(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_CN_MISMATCH, 1765180800),
           "issued for another name; expired");
  const std::string b64 = base64_encode(kEcRootCert, sizeof kEcRootCert);
  std::string pem = "junk\n";
  for (int i = 0; i < 2; i++) {
    pem += "-----BEGIN CERTIFICATE-----\n";
    for (size_t at = 0; at < b64.size(); at += 64) pem += b64.substr(at, 64) + "\n";
    pem += "-----END CERTIFICATE-----\n";
  }
  const auto certs = certificates_from_pem(pem);
  CHECK_EQ(certs.size(), size_t(2));
  if (!certs.empty()) CHECK(certs[0] == DER(kEcRootCert));
  const std::string key_pem = "-----BEGIN PRIVATE KEY-----\n" + base64_encode(kClientKey, sizeof kClientKey) + "\n-----END PRIVATE KEY-----\n";
  CHECK(der_from_pem(key_pem, "PRIVATE KEY") == DER(kClientKey));
  CHECK(der_from_pem(key_pem, "CERTIFICATE").empty());
}

// HTTP/2 over TLS: our upload client and a server connection, each over a session —
// neither layer knows the other is there.
TEST(tls_carries_http2_unchanged) {
  using namespace wr::http2;
  Pair p(client_config(), server_config());
  std::string log;
  hpack::Decoder decoder;
  Connection::Events se;
  Connection* server_ptr = nullptr;
  se.on_headers = [&](uint32_t stream, const Bytes& block, bool) {
    hpack::HeaderList h;
    decoder.decode(block, h);
    for (const auto& x : h)
      if (x.name == ":path") log += "request " + x.value + " | ";
    (void)stream;
  };
  size_t received = 0;
  se.on_data = [&](uint32_t stream, const uint8_t*, size_t n, bool end) {
    received += n;
    if (end) {
      log += "body " + std::to_string(received) + " | ";
      Bytes block;
      hpack::Encoder().encode({{":status", "201"}}, block);
      server_ptr->send_headers(stream, block, true);
    }
  };
  Connection server(http2::Role::server, se);
  server_ptr = &server;
  Client::Events ce;
  ce.on_response = [&](uint32_t, int status, const hpack::HeaderList&) { log += "response " + std::to_string(status) + " | "; };
  Client client(ce);
  // The plumbing: HTTP/2 bytes into TLS, TLS plaintext into HTTP/2.
  server.start();
  client.start();
  const uint32_t s = client.request({{":method", "PUT"}, {":scheme", "https"}, {":authority", "ingest.test"},
                                     {":path", "/cam/video/segment-1.cmfv"}, {"content-type", "video/mp4"}},
                                    false);
  Bytes body(10000, 3);
  client.write(s, body.data(), body.size());
  client.end(s);
  for (int i = 0; i < 50; i++) {
    Bytes a = client.take_output(), z = server.take_output();
    if (!a.empty()) p.client.s.write(a.data(), a.size());
    if (!z.empty()) p.server.s.write(z.data(), z.size());
    p.pump();
    if (!p.server.data.empty()) server.receive(p.server.data.data(), p.server.data.size()), p.server.data.clear();
    if (!p.client.data.empty()) client.receive(p.client.data.data(), p.client.data.size()), p.client.data.clear();
    if (a.empty() && z.empty() && !client.has_output() && !server.has_output()) break;
  }
  CHECK_EQ(log, "request /cam/video/segment-1.cmfv | body 10000 | response 201 | ");
}

// What a handshake costs on each side — the numbers C1.24 sizes the P4 with. Printed, not
// checked: the P4's crypto runs in hardware (P-256, RSA's big numbers, SHA, AES), the desktop's
// in software. Memory (P4 only): internal RAM and PSRAM, the lowest point during the
// handshake and what one client + one server hold once connected.
TEST(tls_handshake_cost_on_each_side) {
  clock_for_tests();
  for (int rsa = 0; rsa < 2; rsa++) {
    Config c = client_config();
    Config sc = server_config();
    if (rsa) {
      c.trust_roots = {DER(kRsaRootCert)};
      sc.identity = Identity{DER(kRsaServerCert), {}, {DER(kRsaServerKey), 0}};
    }
    const size_t int0 = free_bytes(true), ps0 = free_bytes(false);
    size_t int_low = int0, ps_low = ps0;
    int64_t client_us = 0, server_us = 0;
    {
      End client(c), server(sc);
      auto timed = [&](int64_t& acc, auto&& fn) {
        const int64_t t = now_us();
        fn();
        acc += now_us() - t;
        int_low = std::min(int_low, free_bytes(true));
        ps_low = std::min(ps_low, free_bytes(false));
      };
      timed(server_us, [&] { server.s.start(); });
      timed(client_us, [&] { client.s.start(); });
      for (int i = 0; i < 20 && (client.s.has_output() || server.s.has_output()); i++) {
        Bytes a = client.s.take_output(), z = server.s.take_output();
        if (!a.empty()) timed(server_us, [&] { server.s.receive(a.data(), a.size()); });
        if (!z.empty()) timed(client_us, [&] { client.s.receive(z.data(), z.size()); });
      }
      CHECK(client.connected && server.connected);
      const size_t int1 = free_bytes(true), ps1 = free_bytes(false);
      std::printf("    %s server, P-256 client with intermediate: client %lld ms, server %lld ms",
                  rsa ? "RSA-2048" : "P-256", (long long)(client_us / 1000), (long long)(server_us / 1000));
      if (int0)
        std::printf("; internal RAM: lowest -%zu KB, connected pair -%zu KB; PSRAM: lowest -%zu KB, pair -%zu KB",
                    (int0 - int_low) / 1024, (int0 - int1) / 1024, (ps0 - ps_low) / 1024, (ps0 - ps1) / 1024);
      std::printf("\n");
    }
  }
}

TEST(tls13_a_session_ticket_arriving_with_data_neither_hides_the_data_nor_fails_a_write) {
  // C1.25, found on the P4 against connectedhomeip's push_av_server (Python ssl sends a ticket after
  // the handshake). The ticket came in ONE piece with the server's answer, and then nothing more:
  // mbedTLS answers the first read with WANT_READ (it keeps the ticket for the next call) — taken for
  // "nothing to read", the answer stayed unread — and the next write processed the ticket instead
  // and answered RECEIVED_NEW_SESSION_TICKET, which failed the connection.
  clock_for_tests();
  Config s = server_config();
  s.issue_tickets = true;
  Config c = client_config();
  c.offer_psk_modes = true;  // else an mbedTLS server sends none (OpenSSL / Python send them anyway)
  End client(c), server(s);
  std::string error;
  CHECK(server.s.start(&error));
  CHECK(client.s.start(&error));
  CHECK_EQ(error, "");
  // The handshake. An mbedTLS server writes its tickets with its NEXT read or write: whatever it sends
  // once the client is connected is held back, to arrive together with its answer.
  Bytes held;
  for (int i = 0; i < 100 && (client.s.has_output() || server.s.has_output()); i++) {
    Bytes a = client.s.take_output(), z = server.s.take_output();
    Pair::deliver(server.s, a, 0);
    if (client.connected) held.insert(held.end(), z.begin(), z.end());
    else Pair::deliver(client.s, z, 0);
  }
  CHECK(client.connected && server.connected);
  // The server answers (its two tickets go first); tickets and answer reach the client together.
  const std::string answer = "HTTP/2 answer";
  CHECK(server.s.write(reinterpret_cast<const uint8_t*>(answer.data()), answer.size()));
  Bytes z = server.s.take_output();
  held.insert(held.end(), z.begin(), z.end());
  CHECK(held.size() > answer.size() + 2 * 100);  // the tickets are in it (each well over 100 bytes)
  client.s.receive(held.data(), held.size());
  CHECK_EQ(std::string(client.data.begin(), client.data.end()), answer);  // not left behind the ticket
  // And the client's next write goes out.
  const std::string request = "next request";
  CHECK(client.s.write(reinterpret_cast<const uint8_t*>(request.data()), request.size()));
  CHECK(!client.failed);
  Bytes a = client.s.take_output();
  server.s.receive(a.data(), a.size());
  CHECK_EQ(std::string(server.data.begin(), server.data.end()), request);
}
