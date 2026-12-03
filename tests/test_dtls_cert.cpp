// Step 19 — the DTLS certificate and its fingerprint (RFC 8122).

#include <string>

#include "core/base64.h"
#include "core/bytes.h"
#include "core/loop.h"
#include "crypto/sha256.h"
#include "dtls/certificate.h"
#include "pc/local_streamer.h"
#include "pc/peer_connection.h"
#include "psa/crypto.h"
#include "test.h"

using namespace wr;
using dtls::Certificate;

static const int64_t kNoon = 1796299200;  // 2026-12-03 12:00:00 UTC

static dtls::CertificateOptions at(int64_t now) {
  dtls::CertificateOptions o;
  o.now_unix = now;
  return o;
}

TEST(cert_is_a_self_signed_ecdsa_p256_certificate) {
  std::string error;
  auto cert = Certificate::generate(at(kNoon), &error);
  CHECK(cert != nullptr);
  if (!cert) return;
  // A P-256 certificate is small: a 65-byte public key and a ~71-byte signature.
  CHECK(cert->der().size() > 200 && cert->der().size() < 500);
  CHECK_EQ(int(cert->der()[0]), 0x30);  // DER: the outer SEQUENCE

  auto info = dtls::inspect_certificate(cert->der().data(), cert->der().size(), &error);
  CHECK(info.has_value());
  if (!info) return;
  CHECK_EQ(info->version, 3);
  CHECK_EQ(info->subject, std::string("CN=CoreRTC"));
  CHECK_EQ(info->issuer, info->subject);
  CHECK_EQ(info->key_bits, 256);
  CHECK(info->ecdsa_sha256);
  CHECK(info->self_signed);  // the signature verifies with the key inside the certificate
  // From one day ago, for 30 days.
  CHECK_EQ(info->not_before, std::string("2026-12-02 12:00:00"));
  CHECK_EQ(info->not_after, std::string("2027-01-02 12:00:00"));
}

TEST(cert_fingerprint_is_the_sha256_of_the_der_bytes) {
  auto cert = Certificate::generate(at(kNoon));
  CHECK(cert != nullptr);
  if (!cert) return;
  Sha256::Digest d;
  CHECK(Sha256::hash(cert->der().data(), cert->der().size(), d));
  CHECK(d == cert->fingerprint());
  // 32 bytes as "XX:XX:...": 64 hex digits + 31 colons, upper case (RFC 8122 §5).
  std::string text = cert->fingerprint_text();
  CHECK_EQ(text.size(), size_t(95));
  CHECK_EQ(text, dtls::format_fingerprint(d.data(), d.size()));
  for (size_t i = 0; i < text.size(); i++) {
    if (i % 3 == 2) CHECK(text[i] == ':');
    else CHECK((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'A' && text[i] <= 'F'));
  }
  const uint8_t two[] = {0x0f, 0xeb};
  CHECK_EQ(dtls::format_fingerprint(two, 2), std::string("0F:EB"));
}

TEST(cert_one_changed_byte_breaks_the_signature_and_the_fingerprint) {
  auto cert = Certificate::generate(at(kNoon));
  CHECK(cert != nullptr);
  if (!cert) return;
  // Rename "CoreRTC" to "ForeRTC" in BOTH names (issuer and subject), so the
  // certificate still parses and still claims to be self-issued.
  Bytes forged = cert->der();
  int renamed = 0;
  for (size_t i = 0; i + 7 <= forged.size(); i++)
    if (std::string(forged.begin() + long(i), forged.begin() + long(i) + 7) == "CoreRTC") {
      forged[i] = 'F';
      renamed++;
    }
  CHECK_EQ(renamed, 2);
  auto info = dtls::inspect_certificate(forged.data(), forged.size());
  CHECK(info.has_value());
  if (info) {
    CHECK_EQ(info->subject, std::string("CN=ForeRTC"));
    CHECK(!info->self_signed);  // the signature was made over the ORIGINAL bytes
  }
  // And the peer would notice anyway: the hash no longer matches the SDP.
  Sha256::Digest d;
  CHECK(Sha256::hash(forged.data(), forged.size(), d));
  CHECK(d != cert->fingerprint());
}

TEST(cert_each_one_is_different) {
  auto a = Certificate::generate(at(kNoon)), b = Certificate::generate(at(kNoon));
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(a->der() != b->der());  // another key, another serial number
  CHECK(a->fingerprint() != b->fingerprint());
  CHECK(a->private_key_id() != b->private_key_id());
  auto ia = dtls::inspect_certificate(a->der().data(), a->der().size());
  auto ib = dtls::inspect_certificate(b->der().data(), b->der().size());
  CHECK(ia && ib && ia->serial != ib->serial);
}

TEST(cert_private_key_cannot_be_read_out) {
  auto cert = Certificate::generate(at(kNoon));
  CHECK(cert != nullptr);
  if (!cert) return;
  uint8_t buf[128];
  size_t len = 0;
  // The key was created without the EXPORT permission: the library refuses.
  CHECK(psa_export_key(cert->private_key_id(), buf, sizeof buf, &len) == PSA_ERROR_NOT_PERMITTED);
  // The PUBLIC half may always be read: 04 | X (32 bytes) | Y (32 bytes).
  CHECK(psa_export_public_key(cert->private_key_id(), buf, sizeof buf, &len) == PSA_SUCCESS);
  CHECK_EQ(len, size_t(65));
  CHECK_EQ(int(buf[0]), 4);
  // The same 65 bytes are in the certificate: that is what it certifies.
  std::string der(cert->der().begin(), cert->der().end());
  CHECK(der.find(std::string(buf, buf + 65)) != std::string::npos);
  // When the certificate goes, so does the key.
  psa_key_id_t id = cert->private_key_id();
  cert.reset();
  CHECK(psa_export_public_key(id, buf, sizeof buf, &len) == PSA_ERROR_INVALID_HANDLE);
}

TEST(cert_without_a_clock_gets_a_fixed_validity) {
  // A microcontroller that has not learned the time says "1970".
  auto cert = Certificate::generate(at(12));
  CHECK(cert != nullptr);
  if (!cert) return;
  auto info = dtls::inspect_certificate(cert->der().data(), cert->der().size());
  CHECK(info.has_value());
  if (!info) return;
  CHECK_EQ(info->not_before, std::string("2025-01-01 00:00:00"));
  CHECK_EQ(info->not_after, std::string("2054-12-25 00:00:00"));
  CHECK(info->self_signed);

  dtls::CertificateOptions bad = at(kNoon);
  bad.valid_days = -5;  // would end before it starts
  std::string error;
  CHECK(Certificate::generate(bad, &error) == nullptr);
  CHECK(!error.empty());
}

TEST(cert_pem_is_the_der_in_base64) {
  auto cert = Certificate::generate(at(kNoon));
  CHECK(cert != nullptr);
  if (!cert) return;
  std::string pem = cert->pem();
  const std::string head = "-----BEGIN CERTIFICATE-----\n", tail = "-----END CERTIFICATE-----\n";
  CHECK(pem.compare(0, head.size(), head) == 0);
  CHECK(pem.size() > head.size() + tail.size() && pem.compare(pem.size() - tail.size(), tail.size(), tail) == 0);
  std::string body;
  for (char c : pem.substr(head.size(), pem.size() - head.size() - tail.size()))
    if (c != '\n') body += c;
  auto back = base64_decode(body);
  CHECK(back.has_value());
  if (back) CHECK(*back == cert->der());
}

TEST(cert_inspect_refuses_what_is_not_a_certificate) {
  std::string error;
  Bytes junk = from_hex("3082010a0201");
  CHECK(!dtls::inspect_certificate(junk.data(), junk.size(), &error).has_value());
  CHECK(!error.empty());
  CHECK(!dtls::inspect_certificate(nullptr, 0).has_value());
  auto cert = Certificate::generate(at(kNoon));
  CHECK(cert != nullptr);
  if (!cert) return;
  // Cut off in the middle of the signature.
  CHECK(!dtls::inspect_certificate(cert->der().data(), cert->der().size() - 10).has_value());
}

// ---- in the SDP ------------------------------------------------------------------------------

TEST(pc_offer_carries_the_fingerprint_of_its_certificate) {
  EventLoop loop;
  pc::Configuration config;
  config.media.push_back(pc::camera_video_capability());
  config.ice.loopback_only = true;

  // Without a certificate in the configuration, each PeerConnection makes its own.
  pc::PeerConnection one(loop, config), two(loop, config);
  CHECK(one.certificate() && two.certificate());
  if (!one.certificate() || !two.certificate()) return;
  CHECK(one.certificate()->fingerprint() != two.certificate()->fingerprint());
  auto offer = one.create_offer();
  CHECK(offer.has_value());
  if (offer)
    CHECK(offer->sdp.find("a=fingerprint:sha-256 " + one.certificate()->fingerprint_text() + "\r\n") != std::string::npos);

  // A device hands the SAME certificate to every session.
  config.certificate = Certificate::generate();
  CHECK(config.certificate != nullptr);
  pc::PeerConnection a(loop, config), b(loop, config);
  auto oa = a.create_offer(), ob = b.create_offer();
  CHECK(oa && ob);
  if (!oa || !ob || !config.certificate) return;
  std::string line = "a=fingerprint:sha-256 " + config.certificate->fingerprint_text() + "\r\n";
  CHECK(oa->sdp.find(line) != std::string::npos);
  CHECK(ob->sdp.find(line) != std::string::npos);
}
