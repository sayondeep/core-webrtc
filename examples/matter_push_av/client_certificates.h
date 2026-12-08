// client_certificates.h — Step C1.19b: Matter's TLS Certificate Management rules
// for client certificates (ClientCSR, ProvisionClientCertificate,
// RemoveClientCertificate), on top of the library's generic key functions
// (src/tls/keys.h). Plain C++ with Matter's status names; the Matter SDK wires
// the cluster to it in C1.25.
//
//   ClientCSR(nonce, CCDID null)  → a new P-256 key (in PSA) and a new CCDID;
//                                   the CSR and the nonce signed by that key
//   ClientCSR(nonce, CCDID)       → the SAME key again (rotation): a new CSR
//   ProvisionClientCertificate    → the certificate the controller got signed —
//                                   only if it is for this entry's key
//   identity(CCDID)               → tls::Identity for a TLS endpoint (CCDID in
//                                   TLS Client Management's ProvisionEndpoint)
//
// "The certificate is for this key" needs no private key: each entry keeps the
// public key its CSR carried. In the split (C1.25) this table sits on the
// control side with public data only; generate / CSR / sign run where the key
// lives (the streamer), behind the link.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "core/bytes.h"
#include "tls/session.h"

namespace matter_push_av {

using wr::Bytes;

// The statuses the spec's rules end in (Interaction Model status codes).
enum class TlsStatus { success, constraint_error, resource_exhausted, not_found, dynamic_constraint_error, already_exists, failure };
const char* tls_status_name(TlsStatus s);

struct ClientCertificate {
  uint8_t fabric = 0;
  uint16_t ccdid = 0;
  uint32_t key_id = 0;   // the PSA key
  Bytes public_key;      // 65 bytes, from the key (and in its CSR)
  std::optional<Bytes> certificate;  // null until provisioned
  std::vector<Bytes> intermediates;
};

struct ClientCsrResponse {
  uint16_t ccdid = 0;
  Bytes csr;              // DER, ≤ 3000 bytes
  Bytes nonce_signature;  // ec-signature: r ‖ s, 64 bytes
};

class ClientCertificateTable {
 public:
  struct Config {
    size_t max_per_fabric = 2;  // MaxClientCertificates; the spec's minimum is 2
    // Persistent PSA keys (a device): id = key_id_base | fabric << 16 | ccdid. Off: volatile keys.
    bool persistent_keys = false;
    uint32_t key_id_base = 0x10000000;
    std::string csr_subject = "O=Matter,CN=TLS client";  // the spec: any value
    // Collides with another key of the node (an operational key: C1.25 passes the check in).
    std::function<bool(const Bytes& public_key)> collides_elsewhere;
  };
  explicit ClientCertificateTable(Config config) : config_(std::move(config)) {}
  ~ClientCertificateTable();

  TlsStatus client_csr(uint8_t fabric, const Bytes& nonce, std::optional<uint16_t> ccdid, ClientCsrResponse* out);
  TlsStatus provision(uint8_t fabric, uint16_t ccdid, const Bytes& certificate, const std::vector<Bytes>& intermediates);
  TlsStatus remove(uint8_t fabric, uint16_t ccdid);

  const ClientCertificate* find(uint8_t fabric, uint16_t ccdid) const;
  size_t count(uint8_t fabric) const;
  // For a TLS endpoint: certificate, intermediates and the PSA key — none until provisioned.
  std::optional<wr::tls::Identity> identity(uint8_t fabric, uint16_t ccdid) const;

 private:
  ClientCertificate* entry(uint16_t ccdid);
  Config config_;
  std::vector<ClientCertificate> entries_;
};

}  // namespace matter_push_av
