// dtls/certificate.h — the device's DTLS certificate and its fingerprint (Step 19).
//
// The problem. Media will be encrypted with keys that the two peers agree on in
// a DTLS handshake (Step 20), directly over the path ICE found. But a handshake
// only gives you a secure channel to WHOEVER ANSWERED. How does the browser
// know that this is the camera it was told about, and not someone in between?
//
// On the web, a server proves who it is with a certificate signed by an
// authority the browser trusts. A camera on a home network has no domain name
// and no authority. WebRTC does it differently (RFC 8122, RFC 8827 §6.5):
//
//   1. Each peer makes its OWN certificate and signs it itself.
//   2. Each peer puts the HASH of its certificate into its SDP:
//
//          a=fingerprint:sha-256 4A:AD:B9:B1:3F:82:18:3B:54:02:12:DF:3E:5D:49:6B:...
//
//   3. The SDP travels through signaling, the channel both sides trust.
//   4. In the DTLS handshake each peer shows its certificate. The other one
//      hashes it and compares with the fingerprint from the SDP. Equal: this
//      is the peer that signaling introduced. Different: stop.
//
// So the certificate's NAME and DATES mean nothing here, and nobody checks who
// signed it. All trust comes from the fingerprint in the SDP — which is why
// signaling must be protected (WSS, or a Matter session), and why the SDP must
// never be changed on the way.
//
// What is in the certificate (X.509, three parts):
//
//     Certificate
//     ├── to-be-signed part (TBS)
//     │     version 3 · serial number (random) · issuer "CN=CoreRTC"
//     │     validity (not before, not after) · subject "CN=CoreRTC"
//     │     public key: EC, curve P-256, 65 bytes (04 | X | Y)
//     ├── signature algorithm: ECDSA with SHA-256
//     └── signature over the TBS bytes, made with the PRIVATE key
//
//   "Self-signed": issuer = subject, and the signature verifies with the
//   public key inside the same certificate. It proves only that whoever made
//   the certificate holds the private key — the DTLS handshake then asks for
//   that proof again, live.
//
// The encoding is DER: nested tag | length | value. The fingerprint is the
// SHA-256 of exactly those DER bytes, so one changed bit changes it.
//
// Why ECDSA P-256 and not RSA: RFC 8827 requires P-256 support, browsers use
// it by default, and it is small and fast — a 32-byte private key, about 300
// bytes of certificate, made in milliseconds. An RSA-2048 key takes seconds to
// generate on a microcontroller and the certificate is three times the size.
//
// The private key never appears in this code. It is created inside the crypto
// library (PSA, see crypto/psa_init.h) and used through a key id.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "core/bytes.h"
#include "crypto/sha256.h"

namespace wr::dtls {

struct CertificateOptions {
  std::string common_name = "CoreRTC";  // subject and issuer. Nobody checks it.
  // Validity: from one day ago (the other side's clock may be behind) for this
  // many days. Browsers make theirs for 30 days.
  int valid_days = 30;
  // The current time, seconds since 1970. -1: ask the system clock. A device
  // that has not set its clock yet (it would say 1970) gets a fixed, long
  // validity instead — peers compare the fingerprint, not the dates.
  int64_t now_unix = -1;
};

// What a certificate says, read back from its DER bytes.
struct CertificateInfo {
  int version = 0;          // 3
  std::string serial;       // hex
  std::string subject;      // "CN=CoreRTC"
  std::string issuer;
  std::string not_before;   // "2026-12-02 10:00:00" (UTC)
  std::string not_after;
  int key_bits = 0;         // 256
  bool ecdsa_sha256 = false;  // the signature algorithm is ECDSA with SHA-256
  // issuer == subject AND the signature verifies with the certificate's own key
  bool self_signed = false;
};

class Certificate {
 public:
  // Makes a new key pair and a certificate for it. nullptr on failure; *error says why.
  static std::shared_ptr<Certificate> generate(const CertificateOptions& options = {}, std::string* error = nullptr);
  ~Certificate();  // destroys the private key
  Certificate(const Certificate&) = delete;
  Certificate& operator=(const Certificate&) = delete;

  const Bytes& der() const { return der_; }  // what the DTLS handshake sends
  std::string pem() const;                   // the same, as text (for openssl)
  // SHA-256 of der(): the value of a=fingerprint.
  const Sha256::Digest& fingerprint() const { return fingerprint_; }
  std::string fingerprint_text() const;      // "4A:AD:B9:..."
  // The private key, as a PSA key id. Step 20 hands it to the DTLS handshake.
  uint32_t private_key_id() const { return key_id_; }
  int64_t generation_ms() const { return generation_ms_; }  // how long the device needed

 private:
  Certificate() = default;
  Bytes der_;
  Sha256::Digest fingerprint_{};
  uint32_t key_id_ = 0;
  int64_t generation_ms_ = 0;
};

// "4A:AD:B9:..." — upper-case hex pairs joined by colons (RFC 8122 §5).
std::string format_fingerprint(const uint8_t* digest, size_t len);

// Parses a certificate (ours or the peer's) and checks its own signature.
// Never trusts the input. nullopt: not a certificate; *error says why.
std::optional<CertificateInfo> inspect_certificate(const uint8_t* der, size_t len, std::string* error = nullptr);

}  // namespace wr::dtls
