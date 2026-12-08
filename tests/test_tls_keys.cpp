// Step C1.19b — a device's own TLS key (src/tls/keys.h): made in PSA, never
// exported; its signing request and nonce signature checked as a controller
// would; a certificate issued for it (by a small test CA here) carrying a TLS
// handshake with the key still inside PSA.

#include <algorithm>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef ESP_PLATFORM
#include <sys/time.h>
#else
#include <unistd.h>
#endif

#include "core/bytes.h"
#include "mbedtls/asn1.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/x509_csr.h"
#include "psa/crypto.h"
#include "test.h"
#include "tls/keys.h"
#include "tls/session.h"
#include "tls_test_ca.h"

using namespace wr;
using namespace wr::tls;

namespace {

#include "tls_test_certs.inc"

Bytes b(const uint8_t* p, size_t n) { return Bytes(p, p + n); }
#define DER(x) b(x, sizeof x)

double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// A small CA for the tests: the test intermediate signs a certificate for the key in a CSR —
// what push_av_server's /certs/{name}/sign does.
Bytes issue(const Bytes& csr_der, const char* subject = "O=wr test,CN=camera-psa") {
  mbedtls_x509_csr csr;
  mbedtls_x509_csr_init(&csr);
  mbedtls_pk_context issuer_key;
  mbedtls_pk_init(&issuer_key);
  mbedtls_x509_crt issuer;
  mbedtls_x509_crt_init(&issuer);
  mbedtls_x509write_cert w;
  mbedtls_x509write_crt_init(&w);
  Bytes out;
  char issuer_name[256];
  if (mbedtls_x509_csr_parse_der(&csr, csr_der.data(), csr_der.size()) == 0 &&
      mbedtls_pk_parse_key(&issuer_key, kEcIntermediateKey, sizeof kEcIntermediateKey, nullptr, 0) == 0 &&
      mbedtls_x509_crt_parse_der(&issuer, kEcIntermediateCert, sizeof kEcIntermediateCert) == 0 &&
      mbedtls_x509_dn_gets(issuer_name, sizeof issuer_name, &issuer.subject) > 0) {
    const uint8_t serial[] = {0x19, 0x0b};
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, &csr.pk);  // the key FROM THE REQUEST
    mbedtls_x509write_crt_set_issuer_key(&w, &issuer_key);
    mbedtls_x509write_crt_set_serial_raw(&w, const_cast<uint8_t*>(serial), sizeof serial);
    mbedtls_x509write_crt_set_subject_name(&w, subject);
    mbedtls_x509write_crt_set_issuer_name(&w, issuer_name);
    mbedtls_x509write_crt_set_validity(&w, "20250101000000", "20450101000000");
    mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1);
    uint8_t buf[1500];
    const int n = mbedtls_x509write_crt_der(&w, buf, sizeof buf);
    if (n > 0) out.assign(buf + sizeof buf - n, buf + sizeof buf);
  }
  mbedtls_x509write_crt_free(&w);
  mbedtls_x509_crt_free(&issuer);
  mbedtls_pk_free(&issuer_key);
  mbedtls_x509_csr_free(&csr);
  return out;
}

// One handshake in memory: our client with `id` against a server requiring client certificates.
struct Handshake {
  bool client_ok = false, server_ok = false;
  std::string client_why, server_why;
  Peer server_saw;
};
Handshake handshake(const Identity& identity) {
#ifdef ESP_PLATFORM
  if (std::time(nullptr) < 1577836800) {
    timeval tv{1765180800, 0};
    settimeofday(&tv, nullptr);
  }
#endif
  Handshake h;
  Config c;
  c.server_name = "ingest.test";
  c.trust_roots = {DER(kEcRootCert)};
  c.identity = identity;
  c.alpn = {"h2"};
  Config s;
  s.role = Role::server;
  s.identity = Identity{DER(kEcServerCert), {}, {DER(kEcServerKey), 0}};
  s.trust_roots = {DER(kEcRootCert)};
  s.client_auth = ClientAuth::required;
  s.alpn = {"h2"};
  Session::Events ce, se;
  ce.on_connected = [&](const Peer&) { h.client_ok = true; };
  ce.on_failed = [&](Failure, const std::string& w) { h.client_ok = false, h.client_why = w; };
  se.on_connected = [&](const Peer& p) { h.server_ok = true, h.server_saw = p; };
  se.on_failed = [&](Failure, const std::string& w) { h.server_ok = false, h.server_why = w; };
  Session client(c, ce), server(s, se);
  if (!server.start(&h.server_why) || !client.start(&h.client_why)) return h;
  for (int i = 0; i < 50 && (client.has_output() || server.has_output()); i++) {
    Bytes a = client.take_output(), z = server.take_output();
    if (!a.empty()) server.receive(a.data(), a.size());
    if (!z.empty()) client.receive(z.data(), z.size());
  }
  return h;
}

}  // namespace

namespace wr::test_ca {
Bytes issue(const Bytes& csr_der, const char* subject) { return ::issue(csr_der, subject); }
Bytes intermediate() { return DER(kEcIntermediateCert); }
Bytes root() { return DER(kEcRootCert); }
tls::Identity server_identity() { return tls::Identity{DER(kEcServerCert), {}, {DER(kEcServerKey), 0}}; }
bool handshake(const tls::Identity& identity, std::string* why) {
  const Handshake h = ::handshake(identity);
  if (why) *why = h.client_why;
  return h.client_ok && h.server_ok;
}
}  // namespace wr::test_ca

TEST(tls_device_key_signing_request_and_nonce_signature) {
  auto t = std::chrono::steady_clock::now();
  std::string error;
  const uint32_t id = generate_p256({}, &error);
  const double gen_ms = ms_since(t);
  CHECK(id != 0);
  CHECK_EQ(error, "");
  // The public half: 04 ‖ x ‖ y. The private half cannot be exported at all.
  const Bytes pub = public_key(id);
  CHECK_EQ(pub.size(), size_t(65));
  if (!pub.empty()) CHECK_EQ(pub[0], 0x04);
  uint8_t secret[200];
  size_t n = 0;
  CHECK(psa_export_key(psa_key_id_t(id), secret, sizeof secret, &n) == PSA_ERROR_NOT_PERMITTED);

  // The CSR (PKCS#10, DER): readable, its own signature checks out, and it carries OUR key.
  t = std::chrono::steady_clock::now();
  const Bytes csr = make_csr(id, "O=wr test,CN=camera-1", &error);
  const double csr_ms = ms_since(t);
  CHECK(!csr.empty() && csr.size() <= 3000);  // Matter: CSR max 3000
  if (!csr.empty()) CHECK_EQ(csr[0], 0x30);   // SEQUENCE
  auto csr_key = read_csr(csr, &error);
  CHECK(csr_key.has_value());
  if (csr_key) CHECK(*csr_key == pub);

  // The nonce: Matter's controller sends 32 bytes; the signature is raw r ‖ s, 64 bytes.
  Bytes nonce(32);
  for (size_t i = 0; i < nonce.size(); i++) nonce[i] = uint8_t(0xA0 + i);
  t = std::chrono::steady_clock::now();
  const Bytes sig = sign_raw(id, nonce.data(), nonce.size());
  const double sign_ms = ms_since(t);
  CHECK_EQ(sig.size(), size_t(64));
  CHECK(verify_raw(pub, nonce.data(), nonce.size(), sig));  // the controller's check: the SAME key signed both
  Bytes other = nonce;
  other[0] ^= 1;
  CHECK(!verify_raw(pub, other.data(), other.size(), sig));  // another nonce: no
  // Deterministic ECDSA (RFC 6979, what mbedTLS's PK layer chooses): the per-signature secret
  // k is derived from the key and the message, not drawn at random — the same nonce gives the
  // same signature. A repeated or guessable random k gives the private key away (the
  // PlayStation 3's signing key was recovered so); deterministic k cannot repeat by accident.
  const Bytes sig2 = sign_raw(id, nonce.data(), nonce.size());
  CHECK(sig2 == sig);
  // The CSR's own signature is the same kind of pair in DER: SEQUENCE { INTEGER r, INTEGER s }.
  // It is the last thing in the CSR: BIT STRING (03 len 00) holding 30 len 02 .. r .. 02 .. s.
  mbedtls_x509_csr parsed;
  mbedtls_x509_csr_init(&parsed);
  if (mbedtls_x509_csr_parse_der(&parsed, csr.data(), csr.size()) == 0) {
    unsigned char* p = parsed.cri.p + parsed.cri.len;
    const unsigned char* end = parsed.raw.p + parsed.raw.len;
    size_t len = 0;
    CHECK(mbedtls_asn1_get_tag(&p, end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) == 0);
    p += len;
    CHECK(mbedtls_asn1_get_bitstring_null(&p, end, &len) == 0);
    CHECK_EQ(p[0], 0x30);                 // SEQUENCE
    CHECK(len >= 68 && len <= 72);        // vs 64 raw: tags, lengths, and a 00 before an r or s with its top bit set
    CHECK(p + len == end);                // nothing after it
  }
  mbedtls_x509_csr_free(&parsed);
  // Another key's signature does not check out under ours.
  const uint32_t id2 = generate_p256({});
  const Bytes sig_other = sign_raw(id2, nonce.data(), nonce.size());
  CHECK(!verify_raw(pub, nonce.data(), nonce.size(), sig_other));
  std::printf("    P-256 key %.1f ms, CSR (%zu bytes) %.1f ms, nonce signature %.1f ms\n", gen_ms, csr.size(), csr_ms, sign_ms);
  destroy_key(id);
  destroy_key(id2);
  CHECK(public_key(id).empty());
}

TEST(tls_a_forged_signing_request_is_refused) {
  const uint32_t id = generate_p256({});
  Bytes csr = make_csr(id, "O=wr test,CN=camera-1");
  // Change a letter of the subject: the request no longer matches its signature.
  const std::string cn = "camera-1";
  auto at = std::search(csr.begin(), csr.end(), cn.begin(), cn.end());
  CHECK(at != csr.end());
  if (at != csr.end()) *at = 'K';
  std::string error;
  CHECK(!read_csr(csr, &error).has_value());
  CHECK_EQ(error, "its signature does not check out: whoever made it does not hold the key");
  CHECK(!read_csr(Bytes{0x30, 0x03, 0x02, 0x01, 0x00}, &error).has_value());
  destroy_key(id);
}

TEST(tls_certificate_issued_for_the_psa_key_carries_a_handshake) {
  const uint32_t id = generate_p256({});
  const Bytes cert = issue(make_csr(id, "CN=whatever the device asked"));
  CHECK(!cert.empty());
  // ProvisionClientCertificate's check: the certificate is for OUR key.
  CHECK(certificate_key(cert) == public_key(id));
  CHECK(certificate_key(DER(kClientCert)) != public_key(id));
  CHECK(certificate_key(DER(kRsaServerCert)).empty());  // not a P-256 certificate

  // TLS with the key still inside PSA: CertificateVerify is signed where the key lives.
  Identity me{cert, {DER(kEcIntermediateCert)}, {{}, id}};
  const Handshake h = handshake(me);
  CHECK(h.client_ok && h.server_ok);
  CHECK(h.server_saw.subject.find("CN=camera-psa") != std::string::npos);
  CHECK(h.server_saw.fingerprint == fingerprint(cert));

  // Someone else's certificate with our key: refused before anything is sent.
  Identity wrong{DER(kClientCert), {DER(kEcIntermediateCert)}, {{}, id}};
  const Handshake w = handshake(wrong);
  CHECK(!w.client_ok);
  CHECK_EQ(w.client_why, "our certificate is not for our private key");
  destroy_key(id);
}

TEST(tls_a_persistent_key_comes_back_from_storage) {
#ifdef ESP_PLATFORM
  // PSA keeps persistent keys in NVS on the ESP32; this test app does not start NVS (C1.24).
  std::printf("    (persistent keys: desktop only here)\n");
#else
  // PSA writes persistent keys as files in the current folder: work in a temporary one.
  char dir[] = "/tmp/wr_psa_XXXXXX";
  CHECK(mkdtemp(dir) != nullptr);
  char old[1024];
  CHECK(getcwd(old, sizeof old) != nullptr);
  CHECK(chdir(dir) == 0);
  const uint32_t pid = 0x00C119B1;
  destroy_key(pid);  // left over from an interrupted run
  std::string error;
  CHECK_EQ(generate_p256({pid}, &error), pid);
  const Bytes pub = public_key(pid);
  CHECK_EQ(generate_p256({pid}, &error), 0u);  // the id is taken
  CHECK_EQ(error, "a key with this id already exists");
  // Drop it from memory, as a restart would: the next use loads it from storage.
  CHECK(psa_purge_key(psa_key_id_t(pid)) == PSA_SUCCESS);
  CHECK(key_exists(pid));
  CHECK(public_key(pid) == pub);
  const Bytes msg = {1, 2, 3};
  CHECK(verify_raw(pub, msg.data(), msg.size(), sign_raw(pid, msg.data(), msg.size())));
  destroy_key(pid);
  CHECK(!key_exists(pid));
  CHECK(chdir(old) == 0);
  CHECK(rmdir(dir) == 0);  // empty again: destroy removed the file
#endif
}
