// keys.cpp — Step C1.19b: a device's TLS key and signing request, in PSA. See keys.h.

#include "tls/keys.h"

#include <cstdio>
#include <cstring>

#include "crypto/psa_init.h"
#include "crypto/sha256.h"
#include "mbedtls/asn1.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/x509_csr.h"
#include "psa/crypto.h"

namespace wr::tls {

namespace {

std::string code(const char* what, int rc) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%s failed (%d)", what, rc);
  return buf;
}

// The 65-byte point at the end of a SubjectPublicKeyInfo — for P-256:
//   30 59  SEQUENCE
//     30 13  AlgorithmIdentifier { id-ecPublicKey, prime256v1 }
//     03 42 00  BIT STRING, no unused bits
//       04 x(32) y(32)   the uncompressed point
Bytes p256_point(mbedtls_pk_context& pk) {
  if (mbedtls_pk_get_bitlen(&pk) != 256) return {};
  uint8_t buf[200];
  const int n = mbedtls_pk_write_pubkey_der(&pk, buf, sizeof buf);  // written at the END of buf
  if (n < 65) return {};
  const uint8_t* point = buf + sizeof buf - 65;
  if (point[0] != 0x04) return {};
  return Bytes(point, point + 65);
}

// A CSR is SEQUENCE { CertificationRequestInfo, AlgorithmIdentifier, BIT STRING signature }
// (RFC 2986 §4.2). mbedTLS 4 keeps the parsed signature private; the bytes after the
// CertificationRequestInfo are public, so read them: skip the algorithm, take the bit string.
bool csr_signature(const mbedtls_x509_csr& csr, const uint8_t** sig, size_t* sig_len) {
  unsigned char* p = csr.cri.p + csr.cri.len;
  const unsigned char* end = csr.raw.p + csr.raw.len;
  size_t len = 0;
  if (mbedtls_asn1_get_tag(&p, end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return false;
  p += len;  // the AlgorithmIdentifier (sig_oid already told us which)
  if (mbedtls_asn1_get_bitstring_null(&p, end, &len) != 0) return false;
  *sig = p;
  *sig_len = len;
  return true;
}

// ecdsa-with-SHA256: 1.2.840.10045.4.3.2
const uint8_t kEcdsaSha256[] = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02};

}  // namespace

uint32_t generate_p256(const KeyOptions& options, std::string* error) {
  if (!crypto_init()) {
    if (error) *error = "the crypto library did not start";
    return 0;
  }
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attr, 256);
  // Sign — a TLS handshake (CertificateVerify), a CSR, a nonce. No EXPORT: the
  // private half stays in PSA; the public half is always readable.
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_VERIFY_HASH |
                                     PSA_KEY_USAGE_VERIFY_MESSAGE);
  psa_set_key_algorithm(&attr, MBEDTLS_PK_ALG_ECDSA(PSA_ALG_ANY_HASH));
  if (options.persistent_id) psa_set_key_id(&attr, mbedtls_svc_key_id_make(0, options.persistent_id));  // persistent
  psa_key_id_t id = 0;
  const psa_status_t st = psa_generate_key(&attr, &id);
  psa_reset_key_attributes(&attr);
  if (st != PSA_SUCCESS) {
    if (error) *error = st == PSA_ERROR_ALREADY_EXISTS ? "a key with this id already exists" : code("psa_generate_key", int(st));
    return 0;
  }
  return uint32_t(id);
}

bool destroy_key(uint32_t id) {
  // PSA must be running even when nothing else has used it yet (a tool that only destroys).
  return id && crypto_init() && psa_destroy_key(psa_key_id_t(id)) == PSA_SUCCESS;
}

bool key_exists(uint32_t id) {
  if (!id || !crypto_init()) return false;
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  const bool ok = psa_get_key_attributes(psa_key_id_t(id), &attr) == PSA_SUCCESS;
  psa_reset_key_attributes(&attr);
  return ok;
}

Bytes public_key(uint32_t id) {
  uint8_t buf[PSA_EXPORT_PUBLIC_KEY_OUTPUT_SIZE(PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1), 256)];
  size_t n = 0;
  if (psa_export_public_key(psa_key_id_t(id), buf, sizeof buf, &n) != PSA_SUCCESS || n != 65) return {};
  return Bytes(buf, buf + n);
}

Bytes make_csr(uint32_t id, const std::string& subject, std::string* error) {
  mbedtls_pk_context pk;  // the CSR writer's view of the key: a wrapper around the id
  mbedtls_pk_init(&pk);
  mbedtls_x509write_csr csr;
  mbedtls_x509write_csr_init(&csr);
  Bytes out;
  std::string why;
  do {
    int rc = mbedtls_pk_wrap_psa(&pk, psa_key_id_t(id));
    if (rc != 0) { why = code("mbedtls_pk_wrap_psa", rc); break; }
    mbedtls_x509write_csr_set_md_alg(&csr, MBEDTLS_MD_SHA256);  // ecdsa-with-SHA256
    mbedtls_x509write_csr_set_key(&csr, &pk);
    if ((rc = mbedtls_x509write_csr_set_subject_name(&csr, subject.c_str())) != 0) { why = "subject not accepted: " + subject; break; }
    uint8_t buf[1024];
    rc = mbedtls_x509write_csr_der(&csr, buf, sizeof buf);  // written at the END of buf
    if (rc <= 0) { why = code("mbedtls_x509write_csr_der", rc); break; }
    out.assign(buf + sizeof buf - rc, buf + sizeof buf);
  } while (false);
  mbedtls_x509write_csr_free(&csr);
  mbedtls_pk_free(&pk);  // the wrapper, not the key
  if (out.empty() && error) *error = why;
  return out;
}

Bytes sign_raw(uint32_t id, const uint8_t* message, size_t size) {
  uint8_t sig[64];
  size_t n = 0;
  if (psa_sign_message(psa_key_id_t(id), MBEDTLS_PK_ALG_ECDSA(PSA_ALG_SHA_256), message, size, sig, sizeof sig, &n) != PSA_SUCCESS ||
      n != 64)
    return {};
  return Bytes(sig, sig + n);
}

bool verify_raw(const Bytes& pub, const uint8_t* message, size_t size, const Bytes& signature) {
  if (pub.size() != 65 || signature.size() != 64 || !crypto_init()) return false;
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attr, 256);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
  psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
  psa_key_id_t key = 0;
  const bool imported = psa_import_key(&attr, pub.data(), pub.size(), &key) == PSA_SUCCESS;
  psa_reset_key_attributes(&attr);
  if (!imported) return false;
  const bool ok = psa_verify_message(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), message, size, signature.data(), signature.size()) ==
                  PSA_SUCCESS;
  psa_destroy_key(key);
  return ok;
}

std::optional<Bytes> read_csr(const Bytes& der, std::string* error) {
  auto bad = [&](const std::string& why) -> std::optional<Bytes> {
    if (error) *error = why;
    return std::nullopt;
  };
  if (!crypto_init()) return bad("the crypto library did not start");
  mbedtls_x509_csr csr;
  mbedtls_x509_csr_init(&csr);
  std::optional<Bytes> out;
  std::string why;
  do {
    int rc = mbedtls_x509_csr_parse_der(&csr, der.data(), der.size());
    if (rc != 0) { why = code("not a readable PKCS#10 request: mbedtls_x509_csr_parse_der", rc); break; }
    // The request signs its own CertificationRequestInfo (RFC 2986 §4.2): hash it, check
    // the signature with the public key it carries.
    if (csr.sig_oid.len != sizeof kEcdsaSha256 || std::memcmp(csr.sig_oid.p, kEcdsaSha256, sizeof kEcdsaSha256) != 0) {
      why = "not signed with ECDSA and SHA-256";
      break;
    }
    const uint8_t* sig = nullptr;
    size_t sig_len = 0;
    if (!csr_signature(csr, &sig, &sig_len)) { why = "no signature found after the request"; break; }
    Sha256::Digest h;
    if (!Sha256::hash(csr.cri.p, csr.cri.len, h)) { why = "could not hash the request"; break; }
    rc = mbedtls_pk_verify(&csr.pk, MBEDTLS_MD_SHA256, h.data(), h.size(), sig, sig_len);
    if (rc != 0) { why = "its signature does not check out: whoever made it does not hold the key"; break; }
    Bytes point = p256_point(csr.pk);
    if (point.empty()) { why = "not a P-256 key"; break; }
    out = std::move(point);
  } while (false);
  mbedtls_x509_csr_free(&csr);
  if (!out) return bad(why);
  return out;
}

bool is_certificate(const Bytes& der) {
  mbedtls_x509_crt crt;
  mbedtls_x509_crt_init(&crt);
  const bool ok = mbedtls_x509_crt_parse_der(&crt, der.data(), der.size()) == 0 && crt.version == 3;
  mbedtls_x509_crt_free(&crt);
  return ok;
}

Bytes certificate_key(const Bytes& der) {
  mbedtls_x509_crt crt;
  mbedtls_x509_crt_init(&crt);
  Bytes point;
  if (mbedtls_x509_crt_parse_der(&crt, der.data(), der.size()) == 0) point = p256_point(crt.pk);
  mbedtls_x509_crt_free(&crt);
  return point;
}

std::array<uint8_t, 32> fingerprint(const Bytes& der) {
  Sha256::Digest d{};
  Sha256::hash(der.data(), der.size(), d);
  return d;
}

}  // namespace wr::tls
