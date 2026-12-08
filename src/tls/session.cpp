// session.cpp — Step C1.19a: one TLS connection over mbedTLS, sans I/O. See session.h.

#include "tls/session.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "core/base64.h"
#include "crypto/psa_init.h"
#include "crypto/sha256.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#if defined(MBEDTLS_SSL_TICKET_C) && defined(MBEDTLS_SSL_SRV_C)
#include "mbedtls/ssl_ticket.h"
#define WR_TLS_CAN_ISSUE_TICKETS 1
#endif
#include "mbedtls/x509_crt.h"

namespace wr::tls {

namespace {

const size_t kMaxRecordData = 4096;

// Key exchange groups in our order: P-256 first — the P4 computes it in hardware
// (Track A, Step 38b: 15 ms against X25519's 89 ms in software), and every server has it.
const uint16_t kGroups[] = {MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1, MBEDTLS_SSL_IANA_TLS_GROUP_X25519, 0};

// Cipher suites: TLS 1.3's AES-GCM ones (AES in the P4's hardware), and for TLS 1.2
// only ECDHE with AES-GCM — forward secrecy and authenticated encryption, as in
// Mozilla's intermediate profile. ChaCha20 is left out: the P4 build has no ChaCha20.
const int kSuites[] = {MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
                       MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
                       MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
                       MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
                       MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
                       MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
                       0};

std::string hex_error(int code) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "-0x%04X", unsigned(-code));
  return buf;
}

const char* alert_name(int a) {
  switch (a) {
    case MBEDTLS_SSL_ALERT_MSG_HANDSHAKE_FAILURE: return "handshake_failure";
    case MBEDTLS_SSL_ALERT_MSG_BAD_CERT: return "bad_certificate";
    case MBEDTLS_SSL_ALERT_MSG_UNSUPPORTED_CERT: return "unsupported_certificate";
    case MBEDTLS_SSL_ALERT_MSG_CERT_REVOKED: return "certificate_revoked";
    case MBEDTLS_SSL_ALERT_MSG_CERT_EXPIRED: return "certificate_expired";
    case MBEDTLS_SSL_ALERT_MSG_CERT_UNKNOWN: return "certificate_unknown";
    case MBEDTLS_SSL_ALERT_MSG_ILLEGAL_PARAMETER: return "illegal_parameter";
    case MBEDTLS_SSL_ALERT_MSG_UNKNOWN_CA: return "unknown_ca";
    case MBEDTLS_SSL_ALERT_MSG_ACCESS_DENIED: return "access_denied";
    case MBEDTLS_SSL_ALERT_MSG_DECODE_ERROR: return "decode_error";
    case MBEDTLS_SSL_ALERT_MSG_DECRYPT_ERROR: return "decrypt_error";
    case MBEDTLS_SSL_ALERT_MSG_PROTOCOL_VERSION: return "protocol_version";
    case MBEDTLS_SSL_ALERT_MSG_INTERNAL_ERROR: return "internal_error";
    case MBEDTLS_SSL_ALERT_MSG_MISSING_EXTENSION: return "missing_extension";
    case MBEDTLS_SSL_ALERT_MSG_UNRECOGNIZED_NAME: return "unrecognized_name";
    case MBEDTLS_SSL_ALERT_MSG_CERT_REQUIRED: return "certificate_required";
    case MBEDTLS_SSL_ALERT_MSG_NO_APPLICATION_PROTOCOL: return "no_application_protocol";
    default: return "alert";
  }
}

mbedtls_ssl_protocol_version to_mbedtls(Version v) {
  return v == Version::tls1_2 ? MBEDTLS_SSL_VERSION_TLS1_2 : MBEDTLS_SSL_VERSION_TLS1_3;
}

}  // namespace

const char* failure_name(Failure f) {
  switch (f) {
    case Failure::config: return "config";
    case Failure::certificate: return "certificate";
    case Failure::no_certificate: return "no_certificate";
    case Failure::alpn: return "alpn";
    case Failure::version: return "version";
    case Failure::alert: return "alert";
    case Failure::protocol: return "protocol";
  }
  return "?";
}

std::string describe_verify_flags(uint32_t flags, int64_t now_unix) {
  std::string out;
  auto add = [&](uint32_t bit, const char* text) {
    if (!(flags & bit)) return;
    if (!out.empty()) out += "; ";
    out += text;
  };
  add(MBEDTLS_X509_BADCERT_NOT_TRUSTED, "not signed by a root we trust");
  add(MBEDTLS_X509_BADCERT_CN_MISMATCH, "issued for another name");
  add(MBEDTLS_X509_BADCERT_EXPIRED, "expired");
  if (flags & MBEDTLS_X509_BADCERT_FUTURE)
    add(MBEDTLS_X509_BADCERT_FUTURE, now_unix < 1577836800  // before 2020: no real clock yet
                                         ? "not valid yet — the clock is not set"
                                         : "not valid yet");
  add(MBEDTLS_X509_BADCERT_REVOKED, "revoked");
  add(MBEDTLS_X509_BADCERT_KEY_USAGE, "not for this use (key usage)");
  add(MBEDTLS_X509_BADCERT_EXT_KEY_USAGE, "not for this use (extended key usage)");
  add(MBEDTLS_X509_BADCERT_BAD_MD | MBEDTLS_X509_BADCERT_BAD_PK | MBEDTLS_X509_BADCERT_BAD_KEY,
      "a signature or key we do not accept");
  if (out.empty() && flags) out = "certificate check failed (flags " + std::to_string(flags) + ")";
  return out;
}

std::vector<Bytes> certificates_from_pem(const std::string& pem) {
  std::vector<Bytes> out;
  const std::string begin = "-----BEGIN CERTIFICATE-----", end = "-----END CERTIFICATE-----";
  for (size_t at = pem.find(begin); at != std::string::npos; at = pem.find(begin, at)) {
    const size_t stop = pem.find(end, at);
    if (stop == std::string::npos) break;
    std::string body;
    for (char c : pem.substr(at + begin.size(), stop - at - begin.size()))
      if (c != '\n' && c != '\r' && c != ' ') body += c;
    if (auto der = base64_decode(body)) out.push_back(std::move(*der));
    at = stop + end.size();
  }
  return out;
}

Bytes der_from_pem(const std::string& pem, const std::string& label_suffix) {
  for (size_t at = pem.find("-----BEGIN "); at != std::string::npos; at = pem.find("-----BEGIN ", at + 1)) {
    const size_t label_end = pem.find("-----", at + 11);
    if (label_end == std::string::npos) break;
    const std::string label = pem.substr(at + 11, label_end - at - 11);
    if (label.size() < label_suffix.size() || label.compare(label.size() - label_suffix.size(), label_suffix.size(), label_suffix) != 0)
      continue;
    const std::string end = "-----END " + label + "-----";
    const size_t stop = pem.find(end, label_end);
    if (stop == std::string::npos) break;
    std::string body;
    for (char c : pem.substr(label_end + 5, stop - label_end - 5))
      if (c != '\n' && c != '\r' && c != ' ') body += c;
    auto der = base64_decode(body);
    return der ? *der : Bytes();
  }
  return {};
}

// ---------------------------------------------------------------------------
// The mbedTLS objects
// ---------------------------------------------------------------------------

struct Session::Impl {
  mbedtls_ssl_config conf;
  mbedtls_ssl_context ssl;
  mbedtls_x509_crt roots;    // trust_roots
  mbedtls_x509_crt own;      // our certificate, then its intermediates
  mbedtls_pk_context key;
  std::vector<const char*> alpn;  // the library keeps pointers into config_.alpn
#ifdef WR_TLS_CAN_ISSUE_TICKETS
  mbedtls_ssl_ticket_context tickets;  // Config::issue_tickets (a server, for tests)
#endif
  Impl() {
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_init(&ssl);
    mbedtls_x509_crt_init(&roots);
    mbedtls_x509_crt_init(&own);
    mbedtls_pk_init(&key);
#ifdef WR_TLS_CAN_ISSUE_TICKETS
    mbedtls_ssl_ticket_init(&tickets);
#endif
  }
  ~Impl() {
    mbedtls_ssl_free(&ssl);  // before the config it points to
    mbedtls_ssl_config_free(&conf);
#ifdef WR_TLS_CAN_ISSUE_TICKETS
    mbedtls_ssl_ticket_free(&tickets);
#endif
    mbedtls_pk_free(&key);
    mbedtls_x509_crt_free(&own);
    mbedtls_x509_crt_free(&roots);
  }
};

static int send_cb(void* ctx, const unsigned char* buf, size_t len) { return static_cast<Session*>(ctx)->on_send(buf, len); }
static int recv_cb(void* ctx, unsigned char* buf, size_t len) { return static_cast<Session*>(ctx)->on_recv(buf, len); }
static int verify_cb(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
  char subject[256] = "";
  if (depth == 0) mbedtls_x509_dn_gets(subject, sizeof subject, &crt->subject);
  return static_cast<Session*>(ctx)->on_verify(crt->raw.p, crt->raw.len, depth, flags, subject);
}

Session::Session(Config config, Events events) : impl_(new Impl), config_(std::move(config)), ev_(std::move(events)) {}

Session::~Session() = default;

bool Session::start(std::string* error) {
  auto bad = [&](const std::string& why) {
    if (error) *error = why;
    return false;
  };
  if (state_ != State::idle) return bad("already started");
  if (!crypto_init()) return bad("the crypto library did not start");
  Impl& m = *impl_;
  const bool client = config_.role == Role::client;
  int rc = mbedtls_ssl_config_defaults(&m.conf, client ? MBEDTLS_SSL_IS_CLIENT : MBEDTLS_SSL_IS_SERVER,
                                       MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (rc != 0) return bad("mbedtls_ssl_config_defaults failed (" + hex_error(rc) + ")");
  mbedtls_ssl_conf_min_tls_version(&m.conf, to_mbedtls(config_.min_version));
  mbedtls_ssl_conf_max_tls_version(&m.conf, to_mbedtls(config_.max_version));
  mbedtls_ssl_conf_ciphersuites(&m.conf, kSuites);
  mbedtls_ssl_conf_groups(&m.conf, kGroups);
  // TLS 1.3: a fresh (EC)DHE share every time; no resumption that skips it. (offer_psk_modes: tests,
  // so that an mbedTLS server sends tickets; a server sending them is what the client must survive.)
  mbedtls_ssl_conf_tls13_key_exchange_modes(
      &m.conf, client && config_.offer_psk_modes ? MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_ALL
                                                 : MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL);

  // Whom we trust.
  for (const Bytes& der : config_.trust_roots)
    if ((rc = mbedtls_x509_crt_parse_der(&m.roots, der.data(), der.size())) != 0)
      return bad("a trust root is not a readable certificate (" + hex_error(rc) + ")");
  if (client && config_.trust_roots.empty()) return bad("no trust roots: the server could not be checked");
  if (client && config_.server_name.empty()) return bad("no server name: the server's certificate could not be checked");
  if (!client && config_.client_auth != ClientAuth::none && config_.trust_roots.empty())
    return bad("client certificates asked for, but no roots to check them against");
  if (!config_.trust_roots.empty()) mbedtls_ssl_conf_ca_chain(&m.conf, &m.roots, nullptr);
  // The server is always checked; a client certificate as configured.
  mbedtls_ssl_conf_authmode(&m.conf, client                                          ? MBEDTLS_SSL_VERIFY_REQUIRED
                                     : config_.client_auth == ClientAuth::required ? MBEDTLS_SSL_VERIFY_REQUIRED
                                     : config_.client_auth == ClientAuth::optional ? MBEDTLS_SSL_VERIFY_OPTIONAL
                                                                                   : MBEDTLS_SSL_VERIFY_NONE);
  // Who we are.
  if (!client && !config_.identity) return bad("a server needs a certificate and key");
  if (config_.identity) {
    const Identity& id = *config_.identity;
    if ((rc = mbedtls_x509_crt_parse_der(&m.own, id.certificate.data(), id.certificate.size())) != 0)
      return bad("our certificate is not readable (" + hex_error(rc) + ")");
    for (const Bytes& der : id.intermediates)
      if ((rc = mbedtls_x509_crt_parse_der(&m.own, der.data(), der.size())) != 0)
        return bad("an intermediate certificate is not readable (" + hex_error(rc) + ")");
    rc = id.key.psa_key_id ? mbedtls_pk_wrap_psa(&m.key, id.key.psa_key_id)
                           : mbedtls_pk_parse_key(&m.key, id.key.der.data(), id.key.der.size(), nullptr, 0);
    if (rc != 0) return bad("our private key is not usable (" + hex_error(rc) + ")");
    // A certificate for another key would only fail at the peer (a bad CertificateVerify): say it
    // here. Compare the public keys (SubjectPublicKeyInfo DER) — works for RSA, EC and PSA keys.
    {
      uint8_t a[600], b[600];
      const int na = mbedtls_pk_write_pubkey_der(&m.own.pk, a, sizeof a);
      const int nb = mbedtls_pk_write_pubkey_der(&m.key, b, sizeof b);
      if (na <= 0 || nb <= 0 || na != nb || std::memcmp(a + sizeof a - na, b + sizeof b - nb, size_t(na)) != 0)
        return bad("our certificate is not for our private key");
    }
    if ((rc = mbedtls_ssl_conf_own_cert(&m.conf, &m.own, &m.key)) != 0)
      return bad("certificate and key not accepted (" + hex_error(rc) + ")");
  }
  if (!config_.alpn.empty()) {
    for (const std::string& p : config_.alpn) m.alpn.push_back(p.c_str());
    m.alpn.push_back(nullptr);
    if ((rc = mbedtls_ssl_conf_alpn_protocols(&m.conf, m.alpn.data())) != 0) return bad("ALPN list not accepted");
  }
  if (config_.issue_tickets) {
    if (client) return bad("only a server issues session tickets");
#ifdef WR_TLS_CAN_ISSUE_TICKETS
    if ((rc = mbedtls_ssl_ticket_setup(&m.tickets, PSA_ALG_GCM, PSA_KEY_TYPE_AES, 256, 3600)) != 0)
      return bad("session tickets not available (" + hex_error(rc) + ")");
    mbedtls_ssl_conf_session_tickets_cb(&m.conf, mbedtls_ssl_ticket_write, mbedtls_ssl_ticket_parse, &m.tickets);
    mbedtls_ssl_conf_new_session_tickets(&m.conf, 2);  // as Python's ssl (OpenSSL) does
#else
    return bad("this build cannot issue session tickets (MBEDTLS_SSL_TICKET_C)");
#endif
  }
  if ((rc = mbedtls_ssl_setup(&m.ssl, &m.conf)) != 0) return bad("mbedtls_ssl_setup failed (" + hex_error(rc) + ")");
  // SNI and the name the server's certificate must carry (a DNS name, or an IP address).
  if (client && (rc = mbedtls_ssl_set_hostname(&m.ssl, config_.server_name.c_str())) != 0)
    return bad("server name not accepted (" + hex_error(rc) + ")");
  mbedtls_ssl_set_bio(&m.ssl, this, send_cb, recv_cb, nullptr);
  mbedtls_ssl_set_verify(&m.ssl, verify_cb, this);
  state_ = State::handshaking;
  pump();  // the client's ClientHello
  return true;
}

// ---------------------------------------------------------------------------
// The library's I/O: our buffers
// ---------------------------------------------------------------------------

int Session::on_send(const uint8_t* data, size_t size) {
  out_.insert(out_.end(), data, data + size);
  return int(size);
}

int Session::on_recv(uint8_t* buf, size_t size) {
  const size_t left = in_.size() - in_at_;
  if (left == 0) return MBEDTLS_ERR_SSL_WANT_READ;
  const size_t n = std::min(size, left);
  std::copy(in_.begin() + long(in_at_), in_.begin() + long(in_at_ + n), buf);
  for (size_t i = 0; i < n; i++) {  // keep the last bytes (see from_error)
    if (last_in_n_ == last_in_.size()) {
      std::copy(last_in_.begin() + 1, last_in_.end(), last_in_.begin());
      last_in_n_--;
    }
    last_in_[last_in_n_++] = buf[i];
  }
  in_at_ += n;
  if (in_at_ == in_.size()) {
    in_.clear();
    in_at_ = 0;
  }
  return int(n);
}

int Session::on_verify(const uint8_t* der, size_t size, int depth, uint32_t* flags, const std::string& subject) {
  // Called for each certificate of the peer's chain, the deepest first.
  verify_flags_ |= *flags;
  if (depth != 0) return 0;
  peer_.has_certificate = true;
  peer_.subject = subject;
  Sha256::Digest d;
  if (Sha256::hash(der, size, d)) peer_.fingerprint = d;
  // A server asking OPTIONALLY: the library would go on with a bad certificate.
  // Shown, it must check out — stop here, with the reason.
  if (verify_flags_ && config_.role == Role::server && config_.client_auth == ClientAuth::optional)
    return MBEDTLS_ERR_X509_FATAL_ERROR;
  return 0;
}

// ---------------------------------------------------------------------------
// Driving the library
// ---------------------------------------------------------------------------

void Session::receive(const uint8_t* data, size_t size) {
  if (state_ != State::handshaking && state_ != State::connected) return;
  in_.insert(in_.end(), data, data + size);
  pump();
}

Failure Session::from_error(int rc, std::string* why) {
  mbedtls_ssl_context* ssl = &impl_->ssl;
  if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED || rc == MBEDTLS_ERR_X509_FATAL_ERROR) {
    const uint32_t flags = verify_flags_ ? verify_flags_ : mbedtls_ssl_get_verify_result(ssl);
    *why = std::string(config_.role == Role::client ? "the server's" : "the client's") + " certificate: " +
           describe_verify_flags(flags, int64_t(std::time(nullptr)));
    return Failure::certificate;
  }
  if (rc == MBEDTLS_ERR_SSL_NO_CLIENT_CERTIFICATE) {
    *why = "a client certificate is required, and none was sent";
    return Failure::no_certificate;
  }
  if (rc == MBEDTLS_ERR_SSL_NO_APPLICATION_PROTOCOL) {
    *why = "no application protocol (ALPN) both sides speak";
    return Failure::alpn;
  }
  if (rc == MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION) {
    *why = "no TLS version both sides speak";
    return Failure::version;
  }
  if (rc == MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE) {
    *why = "the handshake found nothing in common (TLS version, cipher suite or key exchange group)";
    return Failure::protocol;
  }
  // A record that cannot be decrypted, at one of two moments, has a known cause: a peer
  // stopping the handshake sends its alert under keys the other side no longer (or not
  // yet) reads with — an mbedTLS server encrypts its refusal of our certificate with its
  // handshake keys after we already switched (seen against our receiver; an OpenSSL
  // server's certificate_required reads fine), and a client giving up on our certificate
  // sends an alert an mbedTLS server cannot read (seen with mbedTLS and OpenSSL clients).
  if (rc == MBEDTLS_ERR_SSL_INVALID_MAC && config_.role == Role::client && connected_once_ && !data_received_) {
    *why = std::string("the server refused us right after the handshake (its alert could not be decrypted): ") +
           (config_.identity ? "most likely it did not accept our certificate" : "we sent no certificate — most likely it requires one") +
           " (" + hex_error(rc) + ")";
    return config_.identity ? Failure::certificate : Failure::no_certificate;
  }
  if (rc == MBEDTLS_ERR_SSL_INVALID_MAC && config_.role == Role::server && !connected_once_) {
    *why = "the client stopped the handshake (its alert could not be decrypted): most likely it did not accept our "
           "certificate — its name, root or dates (" + hex_error(rc) + ")";
    return Failure::alert;
  }
  if (rc == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
    const int a = mbedtls_ssl_get_fatal_alert(ssl);
    *why = std::string("the peer sent a fatal alert: ") + alert_name(a) + " (" + std::to_string(a) + ")";
    if (a == MBEDTLS_SSL_ALERT_MSG_CERT_REQUIRED) {
      *why += " — the server requires a client certificate";
      return Failure::no_certificate;
    }
    if (a == MBEDTLS_SSL_ALERT_MSG_NO_APPLICATION_PROTOCOL) return Failure::alpn;
    if (a == MBEDTLS_SSL_ALERT_MSG_HANDSHAKE_FAILURE)
      *why += " — nothing in common (a server limited to TLS 1.2 answers a TLS 1.3-only client this way)";
    if (a == MBEDTLS_SSL_ALERT_MSG_PROTOCOL_VERSION) return Failure::version;
    if (a == MBEDTLS_SSL_ALERT_MSG_BAD_CERT || a == MBEDTLS_SSL_ALERT_MSG_UNKNOWN_CA || a == MBEDTLS_SSL_ALERT_MSG_CERT_EXPIRED ||
        a == MBEDTLS_SSL_ALERT_MSG_CERT_UNKNOWN || a == MBEDTLS_SSL_ALERT_MSG_ACCESS_DENIED)
      return Failure::certificate;
    return Failure::alert;
  }
  if (rc == MBEDTLS_ERR_SSL_UNEXPECTED_MESSAGE) {
    // C1.25c (found mid-upload to a production server): say WHAT came. The record that was refused is still the
    // current one: its type, and for a handshake message its type byte (4 ticket, 13 certificate
    // request, 24 key update) and the reassembly state (a message split over records).
    const int type = ssl->MBEDTLS_PRIVATE(in_msgtype);
    const size_t len = ssl->MBEDTLS_PRIVATE(in_msglen);
    char detail[160];
    if (type == MBEDTLS_SSL_MSG_HANDSHAKE && len > 0 && ssl->MBEDTLS_PRIVATE(in_msg) != nullptr) {
      std::snprintf(detail, sizeof detail, "a handshake message of type %u (record %zu bytes, message %zu, %zu gathered so far)",
                    unsigned(ssl->MBEDTLS_PRIVATE(in_msg)[0]), len, size_t(ssl->MBEDTLS_PRIVATE(in_hslen)),
                    size_t(ssl->MBEDTLS_PRIVATE(in_hsfraglen)));
    } else {
      std::snprintf(detail, sizeof detail, "a record of type %d (%zu bytes; %zu bytes of a split handshake message pending)", type,
                    len, size_t(ssl->MBEDTLS_PRIVATE(in_hsfraglen)));
    }
    *why = std::string("unexpected message from the peer: ") + detail;
    // The decrypted record, its type byte and padding, and what lies behind it in the buffer
    // (records are read to a fixed place at the start of a 16 KB buffer: these bytes are inside it).
    const unsigned char* m = ssl->MBEDTLS_PRIVATE(in_msg);
    if (m != nullptr && len < 64) {
      *why += "; bytes:";
      for (size_t i = 0; i < len + 1 + 24; i++) {
        char hex[4];
        std::snprintf(hex, sizeof hex, i == len ? "|%02x" : " %02x", unsigned(m[i]));
        *why += hex;
      }
    }
    *why += "; the last bytes from the network:";
    for (size_t i = 0; i < last_in_n_; i++) {
      char hex[4];
      std::snprintf(hex, sizeof hex, " %02x", unsigned(last_in_[i]));
      *why += hex;
    }
    *why += " (" + hex_error(rc) + ")";
    return Failure::protocol;
  }
  *why = "TLS error " + hex_error(rc);
  return Failure::protocol;
}

void Session::pump() {
  mbedtls_ssl_context* ssl = &impl_->ssl;
  int idle_reads = 0;  // reads in a row that brought nothing (see WANT_READ below)
  for (int round = 0; round < 1000; round++) {
    if (state_ == State::handshaking) {
      const int rc = mbedtls_ssl_handshake(ssl);
      if (rc == 0) {
        handshake_done();
        continue;  // data may have come with the last flight
      }
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) return;
      // TLS 1.3: a server may send tickets right after the handshake; we do not resume.
      if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue;
      std::string why;
      const Failure f = from_error(rc, &why);
      return fail(f, why);
    }
    if (state_ != State::connected && state_ != State::closed) return;
    if (peer_closed_) return;
    uint8_t buf[2048];
    const int rc = mbedtls_ssl_read(ssl, buf, sizeof buf);
    if (rc > 0) {
      data_received_ = true;
      idle_reads = 0;
      if (ev_.on_data) ev_.on_data(buf, size_t(rc));
      continue;
    }
    if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
      peer_closed_ = true;
      if (ev_.on_closed) ev_.on_closed();
      return;
    }
    // TLS 1.3 (C1.25, found on the P4 against push_av_server): when the library meets a session
    // ticket it does NOT process it — it remembers it and answers WANT_READ, to be called again (and
    // mbedtls_ssl_is_handshake_over() says "over" meanwhile: no way to ask). A "nothing to read" here
    // left the ticket pending and every record that came with it unread — the server's answers; it
    // then waits for us, and nothing new arrives to read them — and the next mbedtls_ssl_write()
    // processed the ticket instead. So after WANT_READ, read once more: a pending ticket is processed
    // by it (RECEIVED_NEW_SESSION_TICKET below), and the records behind it are read. Truly nothing
    // left: the second WANT_READ ends it. (Python's ssl sends two tickets: the count starts over.)
    if (rc == MBEDTLS_ERR_SSL_WANT_READ && ++idle_reads <= 1) continue;
    if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) return;
    if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {  // processed (we do not resume): on
      idle_reads = 0;
      continue;
    }
    std::string why;
    const Failure f = from_error(rc, &why);
    return fail(f, why);
  }
}

void Session::handshake_done() {
  mbedtls_ssl_context* ssl = &impl_->ssl;
  peer_.version = mbedtls_ssl_get_version(ssl);
  peer_.cipher_suite = mbedtls_ssl_get_ciphersuite(ssl);
  const char* alpn = mbedtls_ssl_get_alpn_protocol(ssl);
  peer_.alpn = alpn ? alpn : "";
  // RFC 7301: a server that ignores ALPN simply answers without it. We asked for
  // a protocol (h2): without an agreement there is nothing to speak.
  if (!config_.alpn.empty() && peer_.alpn.empty()) {
    mbedtls_ssl_send_alert_message(ssl, MBEDTLS_SSL_ALERT_LEVEL_FATAL, MBEDTLS_SSL_ALERT_MSG_NO_APPLICATION_PROTOCOL);
    return fail(Failure::alpn, "the peer agreed on no application protocol (ALPN)");
  }
  state_ = State::connected;
  connected_once_ = true;
  if (ev_.on_connected) ev_.on_connected(peer_);
  if (state_ == State::connected) flush_pending();
}

bool Session::flush_pending() {
  if (pending_.empty()) return true;
  Bytes data;
  data.swap(pending_);
  return write(data.data(), data.size());
}

bool Session::write(const uint8_t* data, size_t size) {
  if (state_ == State::handshaking || state_ == State::idle) {
    pending_.insert(pending_.end(), data, data + size);
    return true;
  }
  if (state_ != State::connected) return false;
  // At most 4 KB of data per record, on every platform (the P4's out buffer is 4 KB;
  // the desktop's 16 KB): the network below gets small pieces, as the earlier port learned.
  for (int stuck = 0, tickets = 0; size > 0;) {
    const int rc = mbedtls_ssl_write(&impl_->ssl, data, std::min(size, kMaxRecordData));
    if (rc > 0) {
      data += rc;
      size -= size_t(rc);
      stuck = 0;
      continue;
    }
    // TLS 1.3: a session ticket was still pending (see pump()); the library processed it instead of
    // writing. Not an error: write again. (Bounded: a server sends a few tickets, not an endless row.)
    if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET && ++tickets <= 16) continue;
    // Our send never blocks, so the library should not ask to wait; never spin on it.
    if ((rc == MBEDTLS_ERR_SSL_WANT_WRITE || rc == MBEDTLS_ERR_SSL_WANT_READ) && ++stuck < 8) continue;
    std::string why;
    const Failure f = from_error(rc, &why);
    fail(f, why);
    return false;
  }
  return true;
}

Bytes Session::take_output() {
  Bytes out;
  out.swap(out_);
  return out;
}

void Session::close() {
  if (state_ != State::connected) return;
  mbedtls_ssl_close_notify(&impl_->ssl);
  state_ = State::closed;  // we send nothing more; what the peer sends is still read
}

void Session::fail(Failure f, const std::string& why) {
  if (state_ == State::failed) return;
  state_ = State::failed;
  pending_.clear();
  if (ev_.on_failed) ev_.on_failed(f, why);
}

}  // namespace wr::tls
