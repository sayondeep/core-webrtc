// client_certificates.cpp — Step C1.19b: Matter's client certificate rules. See client_certificates.h.
// Each rule cites TLS Certificate Management (spec: src/tls/TLSCertificateManagement.adoc).

#include "client_certificates.h"

#include "tls/keys.h"

namespace matter_push_av {

namespace {
const size_t kNonceBytes = 32;           // ClientCSR Nonce: octstr 32
const size_t kMaxCertificateBytes = 3000;  // ClientCertificate / IntermediateCertificates: max 3000
const size_t kMaxIntermediates = 10;     // IntermediateCertificates: max 10
const size_t kMaxCsrBytes = 3000;        // ClientCSRResponse CSR: max 3000
}  // namespace

const char* tls_status_name(TlsStatus s) {
  switch (s) {
    case TlsStatus::success: return "SUCCESS";
    case TlsStatus::constraint_error: return "CONSTRAINT_ERROR";
    case TlsStatus::resource_exhausted: return "RESOURCE_EXHAUSTED";
    case TlsStatus::not_found: return "NOT_FOUND";
    case TlsStatus::dynamic_constraint_error: return "DYNAMIC_CONSTRAINT_ERROR";
    case TlsStatus::already_exists: return "ALREADY_EXISTS";
    case TlsStatus::failure: return "FAILURE";
  }
  return "?";
}

ClientCertificateTable::~ClientCertificateTable() {
  if (config_.persistent_keys) return;  // a device's keys outlive the program
  for (const ClientCertificate& e : entries_) wr::tls::destroy_key(e.key_id);
}

ClientCertificate* ClientCertificateTable::entry(uint16_t ccdid) {
  for (ClientCertificate& e : entries_)
    if (e.ccdid == ccdid) return &e;
  return nullptr;
}

const ClientCertificate* ClientCertificateTable::find(uint8_t fabric, uint16_t ccdid) const {
  for (const ClientCertificate& e : entries_)
    if (e.ccdid == ccdid && e.fabric == fabric) return &e;
  return nullptr;
}

size_t ClientCertificateTable::count(uint8_t fabric) const {
  size_t n = 0;
  for (const ClientCertificate& e : entries_) n += e.fabric == fabric;
  return n;
}

TlsStatus ClientCertificateTable::client_csr(uint8_t fabric, const Bytes& nonce, std::optional<uint16_t> ccdid,
                                             ClientCsrResponse* out) {
  if (nonce.size() != kNonceBytes) return TlsStatus::constraint_error;
  ClientCertificate* e = nullptr;
  if (!ccdid) {
    // A new key pair and CCDID — unless this fabric already has MaxClientCertificates.
    if (count(fabric) >= config_.max_per_fabric) return TlsStatus::resource_exhausted;
    uint16_t id = 0;  // the lowest free CCDID (0 .. 65534)
    while (entry(id) && id < 65534) id++;
    if (entry(id)) return TlsStatus::resource_exhausted;
    const uint32_t persistent = config_.persistent_keys ? config_.key_id_base | uint32_t(fabric) << 16 | id : 0;
    const uint32_t key = wr::tls::generate_p256({persistent});
    if (!key) return TlsStatus::failure;
    Bytes pub = wr::tls::public_key(key);
    // "If a key collision is detected against any other TLS key pair or Operational credential
    // key pair: discard the new key pair" — DYNAMIC_CONSTRAINT_ERROR.
    bool collision = config_.collides_elsewhere && config_.collides_elsewhere(pub);
    for (const ClientCertificate& other : entries_) collision = collision || other.public_key == pub;
    if (collision || pub.empty()) {
      wr::tls::destroy_key(key);
      return pub.empty() ? TlsStatus::failure : TlsStatus::dynamic_constraint_error;
    }
    entries_.push_back(ClientCertificate{fabric, id, key, std::move(pub), std::nullopt, {}});
    e = &entries_.back();
  } else {
    // Rotation: the existing key of this CCDID — this fabric's only.
    e = entry(*ccdid);
    if (!e || e->fabric != fabric) return TlsStatus::not_found;
  }
  out->ccdid = e->ccdid;
  out->csr = wr::tls::make_csr(e->key_id, config_.csr_subject);
  out->nonce_signature = wr::tls::sign_raw(e->key_id, nonce.data(), nonce.size());
  if (out->csr.empty() || out->csr.size() > kMaxCsrBytes || out->nonce_signature.size() != 64) return TlsStatus::failure;
  return TlsStatus::success;
}

TlsStatus ClientCertificateTable::provision(uint8_t fabric, uint16_t ccdid, const Bytes& certificate,
                                            const std::vector<Bytes>& intermediates) {
  // The command's field constraints first (the Interaction Model checks them before the cluster).
  if (certificate.size() > kMaxCertificateBytes || intermediates.size() > kMaxIntermediates) return TlsStatus::constraint_error;
  for (const Bytes& i : intermediates)
    if (i.size() > kMaxCertificateBytes) return TlsStatus::constraint_error;
  // Then the cluster's rules, in the spec's order.
  if (entries_.empty()) return TlsStatus::not_found;
  const auto fp = wr::tls::fingerprint(certificate);
  for (const ClientCertificate& e : entries_)
    if (e.fabric == fabric && e.certificate && wr::tls::fingerprint(*e.certificate) == fp) return TlsStatus::already_exists;
  ClientCertificate* e = entry(ccdid);
  if (!e || e->fabric != fabric) return TlsStatus::not_found;
  // "Any invalid TLS Certificate": each must be a readable X.509 v3 DER certificate.
  if (!wr::tls::is_certificate(certificate)) return TlsStatus::dynamic_constraint_error;
  for (const Bytes& i : intermediates)
    if (!wr::tls::is_certificate(i)) return TlsStatus::dynamic_constraint_error;
  const Bytes key = wr::tls::certificate_key(certificate);  // empty: not a P-256 key, so not ours either
  // "The public key of the passed in ClientCertificate does not correspond to the private key."
  if (key != e->public_key) return TlsStatus::dynamic_constraint_error;
  e->certificate = certificate;
  e->intermediates = intermediates;
  return TlsStatus::success;
}

TlsStatus ClientCertificateTable::remove(uint8_t fabric, uint16_t ccdid) {
  for (auto it = entries_.begin(); it != entries_.end(); ++it)
    if (it->ccdid == ccdid && it->fabric == fabric) {
      wr::tls::destroy_key(it->key_id);  // the key goes with its entry, persistent ones from storage too
      entries_.erase(it);
      return TlsStatus::success;
    }
  return TlsStatus::not_found;
}

std::optional<wr::tls::Identity> ClientCertificateTable::identity(uint8_t fabric, uint16_t ccdid) const {
  const ClientCertificate* e = find(fabric, ccdid);
  if (!e || !e->certificate) return std::nullopt;
  wr::tls::Identity id;
  id.certificate = *e->certificate;
  id.intermediates = e->intermediates;
  id.key.psa_key_id = e->key_id;
  return id;
}

}  // namespace matter_push_av
