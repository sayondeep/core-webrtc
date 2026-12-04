#include "dtls/certificate.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "core/base64.h"
#include "crypto/psa_init.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "platform/platform.h"
#include "psa/crypto.h"

namespace wr::dtls {

static std::string lib_error(const char* what, int code) {
  char buf[96];
  std::snprintf(buf, sizeof buf, "%s failed (%d, -0x%04x)", what, code, unsigned(-code));
  return buf;
}

static bool fail(std::string* error, const std::string& why) {
  if (error) *error = why;
  return false;
}

// Seconds since 1970 -> "YYYYMMDDhhmmss" (UTC), the form the X.509 writer wants.
static std::string x509_time(int64_t unix_seconds) {
  std::time_t t = std::time_t(unix_seconds);
  std::tm tm{};
  gmtime_r(&t, &tm);
  char buf[32];
  std::snprintf(buf, sizeof buf, "%04d%02d%02d%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec);
  return buf;
}

std::string format_fingerprint(const uint8_t* digest, size_t len) {
  static const char* hex = "0123456789ABCDEF";
  std::string s;
  for (size_t i = 0; i < len; i++) {
    if (i) s += ':';
    s += hex[digest[i] >> 4];
    s += hex[digest[i] & 15];
  }
  return s;
}

// ---------------------------------------------------------------------------
// generate
// ---------------------------------------------------------------------------

std::shared_ptr<Certificate> Certificate::generate(const CertificateOptions& options, std::string* error) {
  int64_t started = platform::now_ms();
  if (!crypto_init()) {
    fail(error, "the crypto library did not start");
    return nullptr;
  }

  // ---- 1. The key pair: a random 256-bit number (private) and the curve
  //         point it produces (public). It is made INSIDE the library and we
  //         get only an id. No EXPORT usage: nothing can read the private key
  //         back out, it can only be asked to sign.
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));  // the NIST P curves
  psa_set_key_bits(&attr, 256);                                                // P-256
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_VERIFY_HASH);
  // Which ECDSA: "the variant this build of the library prefers", with any
  // hash. Builds with deterministic ECDSA (RFC 6979: the per-signature random
  // number is derived from the key and the message, so a weak random
  // generator cannot leak the key) use that one, and the DTLS server only
  // accepts a certificate key whose policy says exactly that (Step 20).
  psa_set_key_algorithm(&attr, MBEDTLS_PK_ALG_ECDSA(PSA_ALG_ANY_HASH));
  psa_key_id_t key = 0;
  psa_status_t st = psa_generate_key(&attr, &key);
  if (st != PSA_SUCCESS) {
    fail(error, lib_error("psa_generate_key", int(st)));
    return nullptr;
  }

  // ---- 2. Fill in the certificate.
  mbedtls_pk_context pk;  // the X.509 writer's view of the key: a wrapper around the id
  mbedtls_pk_init(&pk);
  mbedtls_x509write_cert crt;
  mbedtls_x509write_crt_init(&crt);
  std::shared_ptr<Certificate> out;
  std::string why;
  do {
    int rc = mbedtls_pk_wrap_psa(&pk, key);
    if (rc != 0) { why = lib_error("mbedtls_pk_wrap_psa", rc); break; }

    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);  // sign SHA-256(TBS)
    // Self-signed: the same key is the subject's key and the issuer's key.
    mbedtls_x509write_crt_set_subject_key(&crt, &pk);
    mbedtls_x509write_crt_set_issuer_key(&crt, &pk);

    // Serial number: random, positive (top bit clear), not zero (RFC 5280 §4.1.2.2).
    uint8_t serial[16];
    if (psa_generate_random(serial, sizeof serial) != PSA_SUCCESS) { why = "no random numbers"; break; }
    serial[0] = uint8_t((serial[0] & 0x7f) | 0x40);
    rc = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof serial);
    if (rc != 0) { why = lib_error("set_serial", rc); break; }

    std::string name = "CN=" + options.common_name;
    rc = mbedtls_x509write_crt_set_subject_name(&crt, name.c_str());
    if (rc == 0) rc = mbedtls_x509write_crt_set_issuer_name(&crt, name.c_str());
    if (rc != 0) { why = lib_error("set_name", rc); break; }

    // Validity. Is the clock set? Before 2025 means "no": a microcontroller
    // without network time starts at 1970.
    static const int64_t kDay = 24 * 3600;
    static const int64_t kClockIsSet = 1735689600;  // 2025-01-01 00:00:00 UTC
    int64_t now = options.now_unix >= 0 ? options.now_unix : int64_t(std::time(nullptr));
    int64_t from, to;
    if (now >= kClockIsSet) {
      from = now - kDay;
      to = now + int64_t(options.valid_days) * kDay;
    } else {
      from = kClockIsSet;                // 2025-01-01
      to = kClockIsSet + 10950 * kDay;   // + 30 years
    }
    if (to <= from) { why = "valid_days must be positive"; break; }
    rc = mbedtls_x509write_crt_set_validity(&crt, x509_time(from).c_str(), x509_time(to).c_str());
    if (rc != 0) { why = lib_error("set_validity", rc); break; }

    // One extension: "this is not a certificate authority". (Version 3 with an
    // EMPTY extension list is not valid DER for X.509; strict parsers reject it.)
    rc = mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1);
    if (rc != 0) { why = lib_error("set_basic_constraints", rc); break; }

    // ---- 3. Encode and sign. The writer fills the buffer from the END and
    //         returns the length.
    uint8_t buf[1024];
    rc = mbedtls_x509write_crt_der(&crt, buf, sizeof buf);
    if (rc <= 0) { why = lib_error("mbedtls_x509write_crt_der", rc); break; }

    out.reset(new Certificate());
    out->der_.assign(buf + sizeof buf - size_t(rc), buf + sizeof buf);
    // ---- 4. The fingerprint: SHA-256 over the DER bytes, signature included.
    if (!Sha256::hash(out->der_.data(), out->der_.size(), out->fingerprint_)) {
      why = "SHA-256 failed";
      out.reset();
      break;
    }
    out->key_id_ = key;
  } while (false);

  mbedtls_x509write_crt_free(&crt);
  mbedtls_pk_free(&pk);  // frees the wrapper, not the key
  if (!out) {
    psa_destroy_key(key);
    fail(error, why);
    return nullptr;
  }
  out->generation_ms_ = platform::now_ms() - started;
  return out;
}

Certificate::~Certificate() {
  if (key_id_) psa_destroy_key(key_id_);
}

std::string Certificate::fingerprint_text() const { return format_fingerprint(fingerprint_.data(), fingerprint_.size()); }

// PEM = the DER bytes in Base64, 64 characters per line, between two marker lines.
std::string Certificate::pem() const {
  std::string b64 = base64_encode(der_.data(), der_.size());
  std::string s = "-----BEGIN CERTIFICATE-----\n";
  for (size_t i = 0; i < b64.size(); i += 64) s += b64.substr(i, 64) + "\n";
  return s + "-----END CERTIFICATE-----\n";
}

// ---------------------------------------------------------------------------
// inspect
// ---------------------------------------------------------------------------

// One DER element: tag | length | value. Lengths below 128 take one byte;
// longer ones are 0x81 nn or 0x82 nn nn. On success *value points at the value.
static bool der_element(const uint8_t*& p, const uint8_t* end, uint8_t* tag, const uint8_t** value, size_t* len) {
  if (end - p < 2) return false;
  *tag = *p++;
  size_t n = *p++;
  if (n & 0x80) {
    size_t count = n & 0x7f;
    if (count == 0 || count > 2 || size_t(end - p) < count) return false;
    n = 0;
    while (count--) n = n << 8 | *p++;
  }
  if (size_t(end - p) < n) return false;
  *value = p;
  *len = n;
  p += n;
  return true;
}

static std::string show_time(const mbedtls_x509_time& t) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "%04d-%02d-%02d %02d:%02d:%02d", t.year, t.mon, t.day, t.hour, t.min, t.sec);
  return buf;
}

std::optional<CertificateInfo> inspect_certificate(const uint8_t* der, size_t len, std::string* error) {
  if (!crypto_init()) {
    fail(error, "the crypto library did not start");
    return std::nullopt;
  }
  mbedtls_x509_crt crt;
  mbedtls_x509_crt_init(&crt);
  int rc = mbedtls_x509_crt_parse_der(&crt, der, len);
  if (rc != 0) {
    mbedtls_x509_crt_free(&crt);
    fail(error, lib_error("not a certificate: parsing", rc));
    return std::nullopt;
  }

  CertificateInfo info;
  info.version = crt.version;
  char text[256];
  if (mbedtls_x509_serial_gets(text, sizeof text, &crt.serial) > 0) info.serial = text;
  if (mbedtls_x509_dn_gets(text, sizeof text, &crt.subject) > 0) info.subject = text;
  if (mbedtls_x509_dn_gets(text, sizeof text, &crt.issuer) > 0) info.issuer = text;
  info.not_before = show_time(crt.valid_from);
  info.not_after = show_time(crt.valid_to);
  info.key_bits = int(mbedtls_pk_get_bitlen(&crt.pk));
  // The signature algorithm is an object identifier: 1.2.840.10045.4.3.2 = ecdsa-with-SHA256.
  static const uint8_t kEcdsaSha256[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
  info.ecdsa_sha256 = crt.sig_oid.len == sizeof kEcdsaSha256 && std::memcmp(crt.sig_oid.p, kEcdsaSha256, sizeof kEcdsaSha256) == 0;

  // Check the signature ourselves, to see what "signed" means:
  //
  //   Certificate ::= SEQUENCE { TBS, signatureAlgorithm, signature BIT STRING }
  //
  // The parser tells us where the TBS bytes are. Right behind them come the
  // algorithm (skipped) and the signature. Valid when
  //   verify(public key from the TBS, SHA-256(TBS bytes), signature) says yes.
  bool signature_ok = false;
  const uint8_t* p = crt.tbs.p + crt.tbs.len;
  const uint8_t* end = crt.raw.p + crt.raw.len;
  uint8_t tag;
  const uint8_t* value;
  size_t value_len;
  Sha256::Digest tbs_hash;
  if (info.ecdsa_sha256 && der_element(p, end, &tag, &value, &value_len) && tag == 0x30 &&  // the algorithm
      der_element(p, end, &tag, &value, &value_len) && tag == 0x03 && value_len > 1 &&      // BIT STRING
      value[0] == 0 &&  // its first byte counts unused bits: none
      Sha256::hash(crt.tbs.p, crt.tbs.len, tbs_hash)) {
    signature_ok = mbedtls_pk_verify(&crt.pk, MBEDTLS_MD_SHA256, tbs_hash.data(), tbs_hash.size(), value + 1,
                                     value_len - 1) == 0;
  }
  bool same_name = crt.issuer_raw.len == crt.subject_raw.len &&
                   std::memcmp(crt.issuer_raw.p, crt.subject_raw.p, crt.subject_raw.len) == 0;
  info.self_signed = same_name && signature_ok;

  mbedtls_x509_crt_free(&crt);
  return info;
}

}  // namespace wr::dtls
