// keys.h — Step C1.19b: a device's own TLS key and its certificate signing
// request — the crypto any provisioning scheme needs (Matter's TLS Certificate
// Management, or any other: a cloud's "create certificate from CSR", EST ...).
//
// The flow, Matter's words in brackets:
//
//   device                                          controller / CA
//   generate_p256()       a key pair INSIDE PSA:
//                         only a key id comes back
//   make_csr(id)          PKCS#10: "this public key,  ──► read_csr(): its own signature
//                         signed by its private key"       checks out, so whoever made
//   sign_raw(id, nonce)   the controller's fresh       ──►  it holds the key; verify_raw():
//                         32 bytes, signed [ClientCSR]      the nonce too, by the SAME key
//                                                      ◄──  a certificate for that key
//   certificate_key(cert) == public_key(id)  [ProvisionClientCertificate]
//   tls::Identity{cert, intermediates, {.psa_key_id = id}}  → TLS (session.h)
//
// THE PRIVATE KEY NEVER LEAVES PSA. It cannot be exported (only its public half
// can); it signs where it lives. connectedhomeip's example serializes the key
// bytes into its storage; here storage keeps a key id, and a hardware key
// store can take PSA's place without changing a caller. A persistent key is
// kept by PSA itself (files on the desktop, NVS on the ESP32) under its id.
//
// Two signature encodings for the same two numbers r and s (P-256: 32 bytes each):
//   raw      r ‖ s, 64 bytes — PSA's own output; Matter's ec-signature
//   DER      SEQUENCE { INTEGER r, INTEGER s }, 70-72 bytes — X.509 and TLS
// sign_raw()/verify_raw() use raw; CSRs and certificates carry DER.
//
// Only P-256 for now: Matter's key type (Crypto_GenerateKeypair), and the
// curve the P4 computes in hardware.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

#include "core/bytes.h"

namespace wr::tls {

struct KeyOptions {
  // 0: a volatile key, gone when the program ends. Otherwise a persistent key
  // under this id (PSA's user range 1 .. 0x3FFFFFFF), still there after a restart.
  uint32_t persistent_id = 0;
};

// A new P-256 key pair inside PSA; its id, or 0 and why.
uint32_t generate_p256(const KeyOptions& options, std::string* error = nullptr);
// Forget a key — a persistent one is removed from storage too. False if there was none.
bool destroy_key(uint32_t id);
// Whether PSA holds a key under this id (a persistent key: loads it from storage).
bool key_exists(uint32_t id);

// The public half: the uncompressed point 04 ‖ x ‖ y, 65 bytes. Empty on failure.
Bytes public_key(uint32_t id);

// A PKCS#10 certificate signing request (DER) for the key, signed by it.
// `subject` like "CN=camera-1,O=Example"; Matter: any value. Empty on failure.
Bytes make_csr(uint32_t id, const std::string& subject, std::string* error = nullptr);

// ECDSA P-256 over SHA-256(message): r ‖ s, 64 bytes (Matter's Crypto_Sign). Empty on failure.
Bytes sign_raw(uint32_t id, const uint8_t* message, size_t size);
// Checks a raw signature against a public key (65-byte point).
bool verify_raw(const Bytes& public_key, const uint8_t* message, size_t size, const Bytes& signature);

// A CSR as the controller sees it: readable, and its own signature checks out
// (whoever made it holds the private key). Its public key (65 bytes), or nullopt and why.
std::optional<Bytes> read_csr(const Bytes& der, std::string* error = nullptr);

// A readable X.509 version 3 certificate in DER (RFC 5280; Matter's "valid TLS certificate").
bool is_certificate(const Bytes& der);
// The public key a certificate carries (65 bytes for P-256; empty if not a P-256 certificate).
Bytes certificate_key(const Bytes& certificate_der);
// SHA-256 of the certificate's DER (Matter's certificate fingerprint).
std::array<uint8_t, 32> fingerprint(const Bytes& certificate_der);

}  // namespace wr::tls
