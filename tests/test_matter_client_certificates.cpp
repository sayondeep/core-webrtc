// Step C1.19b — Matter's TLS Certificate Management rules for client
// certificates (examples/matter_push_av/client_certificates.h): ClientCSR,
// ProvisionClientCertificate, RemoveClientCertificate, each rule of the spec
// checked, and the provisioned certificate carrying a TLS handshake.

#include <string>

#include "../examples/matter_push_av/client_certificates.h"
#include "core/bytes.h"
#include "test.h"
#include "tls/keys.h"
#include "tls_test_ca.h"

using namespace wr;
using namespace matter_push_av;

namespace {

Bytes nonce(uint8_t seed) {
  Bytes n(32);
  for (size_t i = 0; i < n.size(); i++) n[i] = uint8_t(seed + i);
  return n;
}

}  // namespace

TEST(matter_client_csr_makes_a_key_and_proves_it_signed_the_nonce) {
  ClientCertificateTable table({});
  ClientCsrResponse r;
  CHECK(table.client_csr(1, nonce(1), std::nullopt, &r) == TlsStatus::success);
  CHECK_EQ(r.ccdid, 0);
  // The controller's three checks (TLS Compatibility, Client Certificate Management):
  // the CSR's own signature, the nonce signature, and the SAME public key in both.
  std::string why;
  auto csr_key = tls::read_csr(r.csr, &why);
  CHECK(csr_key.has_value());
  CHECK_EQ(r.nonce_signature.size(), size_t(64));
  const Bytes n = nonce(1);
  if (csr_key) CHECK(tls::verify_raw(*csr_key, n.data(), n.size(), r.nonce_signature));
  // The entry: this fabric's, no certificate yet, nothing to connect with.
  const ClientCertificate* e = table.find(1, 0);
  CHECK(e != nullptr);
  if (e) {
    CHECK(!e->certificate);
    if (csr_key) CHECK(e->public_key == *csr_key);
  }
  CHECK(!table.identity(1, 0));
  CHECK(!table.find(2, 0));  // another fabric does not see it

  // The nonce must be 32 bytes.
  CHECK(table.client_csr(1, Bytes(31), std::nullopt, &r) == TlsStatus::constraint_error);
  // MaxClientCertificates (2) per fabric: the third is refused, another fabric still gets one.
  CHECK(table.client_csr(1, nonce(2), std::nullopt, &r) == TlsStatus::success);
  CHECK_EQ(r.ccdid, 1);
  CHECK(table.client_csr(1, nonce(3), std::nullopt, &r) == TlsStatus::resource_exhausted);
  CHECK(table.client_csr(2, nonce(4), std::nullopt, &r) == TlsStatus::success);
  CHECK_EQ(r.ccdid, 2);  // CCDIDs are the node's: unique across fabrics
  // Rotation: a CCDID again → the same key, a new CSR; another fabric's CCDID is not found.
  const Bytes before = table.find(1, 0)->public_key;
  CHECK(table.client_csr(1, nonce(5), uint16_t(0), &r) == TlsStatus::success);
  auto again = tls::read_csr(r.csr);
  CHECK(again && *again == before);
  CHECK(table.client_csr(1, nonce(6), uint16_t(2), &r) == TlsStatus::not_found);
  CHECK(table.client_csr(1, nonce(7), uint16_t(9), &r) == TlsStatus::not_found);
}

TEST(matter_provision_takes_only_a_certificate_for_the_entrys_key) {
  ClientCertificateTable table({});
  ClientCsrResponse r;
  // Nothing provisioned yet: NOT_FOUND.
  CHECK(table.provision(1, 0, Bytes(10, 1), {}) == TlsStatus::not_found);
  CHECK(table.client_csr(1, nonce(1), std::nullopt, &r) == TlsStatus::success);
  ClientCsrResponse r2;
  CHECK(table.client_csr(1, nonce(2), std::nullopt, &r2) == TlsStatus::success);
  const Bytes cert = test_ca::issue(r.csr);
  const Bytes cert2 = test_ca::issue(r2.csr, "O=wr test,CN=second");
  const Bytes chain = test_ca::intermediate();
  CHECK(!cert.empty() && !cert2.empty());

  // Field constraints: > 3000 bytes, > 10 intermediates.
  CHECK(table.provision(1, 0, Bytes(3001, 0x30), {}) == TlsStatus::constraint_error);
  CHECK(table.provision(1, 0, cert, std::vector<Bytes>(11, chain)) == TlsStatus::constraint_error);
  // Not this fabric's CCDID, or none such: NOT_FOUND.
  CHECK(table.provision(2, 0, cert, {chain}) == TlsStatus::not_found);
  CHECK(table.provision(1, 7, cert, {chain}) == TlsStatus::not_found);
  // Not a certificate; an intermediate that is not one: DYNAMIC_CONSTRAINT_ERROR.
  CHECK(table.provision(1, 0, Bytes(100, 0x30), {}) == TlsStatus::dynamic_constraint_error);
  CHECK(table.provision(1, 0, cert, {Bytes(5, 0x30)}) == TlsStatus::dynamic_constraint_error);
  // A certificate for ANOTHER entry's key: DYNAMIC_CONSTRAINT_ERROR — checked with public keys only.
  CHECK(table.provision(1, 0, cert2, {chain}) == TlsStatus::dynamic_constraint_error);
  // The right one.
  CHECK(table.provision(1, 0, cert, {chain}) == TlsStatus::success);
  // The same certificate again (its fingerprint is there): ALREADY_EXISTS.
  CHECK(table.provision(1, 1, cert, {chain}) == TlsStatus::already_exists);
  CHECK(table.provision(1, 1, cert2, {chain}) == TlsStatus::success);

  // Provisioned: an identity, and it carries a TLS handshake with the key inside PSA.
  auto id = table.identity(1, 0);
  CHECK(id.has_value());
  std::string why;
  if (id) CHECK(test_ca::handshake(*id, &why));
  CHECK_EQ(why, "");

  // Remove: the entry and its key go.
  const uint32_t key = table.find(1, 0)->key_id;
  CHECK(table.remove(1, 0) == TlsStatus::success);
  CHECK(!table.find(1, 0));
  CHECK(tls::public_key(key).empty());
  CHECK(table.remove(1, 0) == TlsStatus::not_found);
}

TEST(matter_client_csr_discards_a_key_that_collides) {
  // The node's operational keys are passed in by the Matter layer (C1.25); here one "collides".
  ClientCertificateTable::Config c;
  c.collides_elsewhere = [](const Bytes&) { return true; };
  ClientCertificateTable table(c);
  ClientCsrResponse r;
  CHECK(table.client_csr(1, nonce(1), std::nullopt, &r) == TlsStatus::dynamic_constraint_error);
  CHECK_EQ(table.count(1), size_t(0));  // discarded, nothing kept
}
