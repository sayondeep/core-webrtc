#include "dtls/transport.h"

#include <cstdio>
#include <cstring>

#include "crypto/psa_init.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ssl_ciphersuites.h"
#include "mbedtls/ssl_cookie.h"
#include "mbedtls/x509.h"
#include "mbedtls/x509_crt.h"
#include "platform/platform.h"

namespace wr::dtls {

const char* role_name(Role r) { return r == Role::Client ? "client" : "server"; }

const char* state_name(State s) {
  switch (s) {
    case State::New: return "new";
    case State::Connecting: return "connecting";
    case State::Connected: return "connected";
    case State::Failed: return "failed";
    case State::Closed: return "closed";
  }
  return "?";
}

// ---------------------------------------------------------------------------
// What we offer. Fixed lists, so both ends of OUR builds and Chrome meet on
// the same choice — the defaults would differ between the desktop and the ESP32.
// ---------------------------------------------------------------------------

// ECDHE (fresh key agreement) + ECDSA (our certificate signs) + AES-128-GCM
// (encryption and integrity in one) + SHA-256 (inside the key derivation).
// The suite RFC 8827 §6.5 asks for, and Chrome's first choice in DTLS 1.2.
static const int kCipherSuites[] = {MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, 0};

// The curves for ECDHE, in OUR order of preference: P-256 first, then X25519.
// Step 38b, measured on the P4: P-256 runs on its ECC hardware, X25519 in
// software. With X25519 first (Chrome's favourite) the handshake steps that
// do the key exchange held the event loop 89 ms (client: ClientKeyExchange),
// 64 and 51 ms (server: ServerKeyExchange, reading ClientKeyExchange), every
// other viewer's video with it; on P-256: 15, 24 and 10 ms. Every browser supports P-256,
// and it is also the curve of both certificates, so it must stay in the list
// anyway. (On a desktop both are fast.)
static const uint16_t kGroups[] = {MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1, MBEDTLS_SSL_IANA_TLS_GROUP_X25519, 0};

// use_srtp (RFC 5764): agreed here, keys exported in export_keys(). Without this extension
// Chrome still reports "connected", but installs no SRTP keys and sends no
// media. AES128_CM_HMAC_SHA1_80 is the profile every WebRTC stack must have.
static const mbedtls_ssl_srtp_profile kSrtpProfiles[] = {MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80,
                                                         MBEDTLS_TLS_SRTP_UNSET};

// ---------------------------------------------------------------------------
// The Mbed TLS objects
// ---------------------------------------------------------------------------

struct Transport::Impl {
  mbedtls_ssl_config conf;    // the rules: role, suites, certificate ...
  mbedtls_ssl_context ssl;    // one handshake / one connection
  mbedtls_x509_crt own_cert;  // our certificate, parsed (the library needs it parsed)
  mbedtls_pk_context own_key; // our private key: a wrapper around the PSA key id
  mbedtls_ssl_cookie_ctx cookie;
  std::string setup_error;

  // Handed to us by the key export callback during the handshake, used once
  // it has finished (export_keys), then wiped.
  uint8_t master[48] = {};
  uint8_t client_random[32] = {}, server_random[32] = {};
  bool have_master = false;
  bool master_prf_sha256 = false;  // made with the SHA-256 PRF (our suite's)

  void wipe_master() {
    volatile uint8_t* v = master;
    for (size_t i = 0; i < sizeof master; i++) v[i] = 0;
    have_master = false;
  }

  Impl() {
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_init(&ssl);
    mbedtls_x509_crt_init(&own_cert);
    mbedtls_pk_init(&own_key);
    mbedtls_ssl_cookie_init(&cookie);
  }
  ~Impl() {
    wipe_master();
    mbedtls_ssl_free(&ssl);  // before the config it points to
    mbedtls_ssl_config_free(&conf);
    mbedtls_ssl_cookie_free(&cookie);
    mbedtls_pk_free(&own_key);  // the wrapper only; the key belongs to the Certificate
    mbedtls_x509_crt_free(&own_cert);
  }
};

static std::string hex_error(int code) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "-0x%04x", unsigned(-code));
  return buf;
}

static const char* alert_name(int alert) {
  switch (alert) {
    case 10: return "unexpected_message";
    case 20: return "bad_record_mac";
    case 40: return "handshake_failure";
    case 42: return "bad_certificate";
    case 43: return "unsupported_certificate";
    case 46: return "certificate_unknown";
    case 47: return "illegal_parameter";
    case 48: return "unknown_ca";
    case 49: return "access_denied";
    case 50: return "decode_error";
    case 51: return "decrypt_error";
    case 70: return "protocol_version";
    case 71: return "insufficient_security";
    case 80: return "internal_error";
    case 100: return "no_renegotiation";
    case 110: return "unsupported_extension";
    default: return "alert";
  }
}

// ---- trampolines: Mbed TLS calls plain C functions with a context pointer -----

static int send_cb(void* ctx, const unsigned char* buf, size_t len) {
  return static_cast<Transport*>(ctx)->on_send_for_mbedtls(buf, len);
}
static int recv_cb(void* ctx, unsigned char* buf, size_t len) {
  return static_cast<Transport*>(ctx)->on_recv_for_mbedtls(buf, len);
}
static void set_timer_cb(void* ctx, uint32_t int_ms, uint32_t fin_ms) {
  static_cast<Transport*>(ctx)->on_set_timer_for_mbedtls(int_ms, fin_ms);
}
static int get_timer_cb(void* ctx) { return static_cast<Transport*>(ctx)->on_get_timer_for_mbedtls(); }
static int verify_cb(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
  return static_cast<Transport*>(ctx)->on_verify_for_mbedtls(crt->raw.p, crt->raw.len, depth, flags);
}

static void export_keys_cb(void* ctx, mbedtls_ssl_key_export_type type, const unsigned char* secret, size_t len,
                           const unsigned char client_random[32], const unsigned char server_random[32],
                           mbedtls_tls_prf_types prf) {
  static_cast<Transport*>(ctx)->on_export_keys_for_mbedtls(int(type), secret, len, client_random, server_random,
                                                           int(prf));
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

Transport::Transport(EventLoop& loop, Config config) : loop_(loop), config_(std::move(config)), impl_(new Impl) {
  setup();  // a failure is reported by start(), once the owner listens
}

void Transport::setup() {
  Impl& m = *impl_;
  auto bad = [&](const std::string& what, int rc) { m.setup_error = what + " failed (" + hex_error(rc) + ")"; };
  int rc = 0;
  if (!crypto_init()) {
    m.setup_error = "the crypto library did not start";
    return;
  }
  if (!config_.certificate) {
    m.setup_error = "no certificate";
    return;
  }
  // Our certificate and key. The library keeps POINTERS to both: they live in
  // Impl, and the Certificate (which owns the PSA key) lives in config_.
  if ((rc = mbedtls_x509_crt_parse_der(&m.own_cert, config_.certificate->der().data(),
                                       config_.certificate->der().size())) != 0)
    return bad("parsing our certificate", rc);
  if ((rc = mbedtls_pk_wrap_psa(&m.own_key, config_.certificate->private_key_id())) != 0)
    return bad("wrapping our key", rc);

  // DATAGRAM = DTLS. The library pins it to version 1.2 (it has no DTLS 1.3;
  // Chrome offers 1.3 and falls back).
  if ((rc = mbedtls_ssl_config_defaults(&m.conf,
                                        config_.role == Role::Server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
                                        MBEDTLS_SSL_TRANSPORT_DATAGRAM, MBEDTLS_SSL_PRESET_DEFAULT)) != 0)
    return bad("mbedtls_ssl_config_defaults", rc);
  if ((rc = mbedtls_ssl_conf_own_cert(&m.conf, &m.own_cert, &m.own_key)) != 0) return bad("mbedtls_ssl_conf_own_cert", rc);

  // "Check the peer's certificate, but there is no authority to check it
  // against": OPTIONAL plus our own callback, which compares the fingerprint
  // and fails hard on a mismatch. (REQUIRED would insist on a CA chain.) In
  // the server role OPTIONAL also makes the server ask for the client's
  // certificate (CertificateRequest); handshake_done() checks it came.
  mbedtls_ssl_conf_authmode(&m.conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
  mbedtls_ssl_conf_ciphersuites(&m.conf, kCipherSuites);
  mbedtls_ssl_conf_groups(&m.conf, kGroups);
  if (config_.offer_srtp && (rc = mbedtls_ssl_conf_dtls_srtp_protection_profiles(&m.conf, kSrtpProfiles)) != 0)
    return bad("mbedtls_ssl_conf_dtls_srtp_protection_profiles", rc);
  mbedtls_ssl_conf_handshake_timeout(&m.conf, config_.timeout_min_ms, config_.timeout_max_ms);

  if (config_.role == Role::Server) {
    if (config_.cookies) {
      // The cookie is an HMAC (key made here, never leaves) over the client's
      // id and a timestamp: the server can check it without remembering anything.
      if ((rc = mbedtls_ssl_cookie_setup(&m.cookie)) != 0) return bad("mbedtls_ssl_cookie_setup", rc);
      mbedtls_ssl_conf_dtls_cookies(&m.conf, mbedtls_ssl_cookie_write, mbedtls_ssl_cookie_check, &m.cookie);
    } else {
      mbedtls_ssl_conf_dtls_cookies(&m.conf, nullptr, nullptr, nullptr);  // the defaults would refuse every client
    }
  }

  if ((rc = mbedtls_ssl_setup(&m.ssl, &m.conf)) != 0) return bad("mbedtls_ssl_setup", rc);
  // No socket of its own: Mbed TLS hands datagrams to us and asks us for them.
  mbedtls_ssl_set_bio(&m.ssl, this, send_cb, recv_cb, nullptr);
  mbedtls_ssl_set_timer_cb(&m.ssl, this, set_timer_cb, get_timer_cb);
  mbedtls_ssl_set_mtu(&m.ssl, config_.mtu);
  mbedtls_ssl_set_verify(&m.ssl, verify_cb, this);
  // The master secret and the two randoms, for the SRTP keys (RFC 5764 §4.2).
  // Mbed TLS also has mbedtls_ssl_export_keying_material(), but in 4.1 it
  // reads the randoms through ssl->transform, the record keys in use. On the
  // side that sent the last flight that pointer is still empty right after
  // the handshake (DTLS keeps the new keys aside while the flight may have to
  // be sent again, and switches only when the next record arrives), so the
  // call crashes there. The export callback hands over exactly the three
  // inputs of the PRF; the PRF itself is ours (dtls/prf.h).
  mbedtls_ssl_set_export_keys_cb(&m.ssl, export_keys_cb, this);
}

Transport::~Transport() {
  *alive_ = false;
  srtp_keys_.wipe();
  if (timer_) loop_.cancel_timer(timer_);
}

// ---------------------------------------------------------------------------
// Start, receive, close
// ---------------------------------------------------------------------------

void Transport::start(const std::string& client_id) {
  if (started_ || state_ != State::New) return;
  started_ = true;
  started_ms_ = platform::now_ms();
  set_state(State::Connecting);
  if (state_ != State::Connecting) return;  // the owner reacted by closing us
  if (!impl_->setup_error.empty()) return fail(impl_->setup_error);

  if (config_.role == Role::Server && config_.cookies) {
    // The cookie is bound to this id. Mbed TLS also needs it to accept a ClientHello at all.
    client_id_ = client_id.empty() ? std::string("peer") : client_id;
    int rc = mbedtls_ssl_set_client_transport_id(&impl_->ssl, reinterpret_cast<const uint8_t*>(client_id_.data()),
                                                 client_id_.size());
    if (rc != 0) return fail("mbedtls_ssl_set_client_transport_id failed (" + hex_error(rc) + ")");
  }
  log(std::string("dtls: start as ") + role_name(config_.role) +
      (config_.role == Role::Client ? " -> sending ClientHello"
                                    : (inbox_.empty() ? " -> waiting for the ClientHello"
                                                      : " -> " + std::to_string(inbox_.size()) +
                                                            " datagram(s) arrived early, reading them now")));
  pump(false);
}

// Does the datagram start with a plain-text ClientHello (or a piece of one)?
// Record header: type 22 = handshake, epoch 0 (bytes 3-4) = not encrypted;
// then the handshake header, whose first byte 1 = ClientHello. Every fragment
// of a split ClientHello carries that header too.
static bool is_client_hello(const uint8_t* d, size_t len) {
  return len >= 13 + 12 && d[0] == 22 && d[3] == 0 && d[4] == 0 && d[13] == 1;
}
// ... a ServerHello (the first record of the server's answer flight)?
static bool is_server_hello(const uint8_t* d, size_t len) {
  return len >= 13 + 12 && d[0] == 22 && d[3] == 0 && d[4] == 0 && d[13] == 2;
}

void Transport::receive(const uint8_t* data, size_t len) {
  if (state_ == State::Failed || state_ == State::Closed || len == 0) return;
  stats_.datagrams_in++;
  // A server that has not answered yet can only use a ClientHello: Mbed TLS
  // ends the handshake on any other record at that point ("unexpected
  // message"). So until our ServerHello is out, anything else — a stray
  // record of another epoch, a damaged packet — is dropped here, the way
  // RFC 6347 §4.1.2.7 wants damaged datagrams treated.
  if (config_.role == Role::Server && state_ != State::Connected && !sent_server_hello_ && !is_client_hello(data, len)) {
    stats_.dropped_before_hello++;
    log("dtls: dropped " + describe_datagram(data, len) + ": the server is waiting for a ClientHello");
    return;
  }
  if (!started_) {
    // Too early: no ICE pair to answer on yet. Keep a few; the peer
    // retransmits anyway.
    if (inbox_.size() < kMaxEarlyDatagrams) inbox_.emplace_back(data, data + len);
    else stats_.dropped_before_start++;
    return;
  }
  // A ClientHello once the handshake is over is a stray copy of one Chrome
  // retransmitted while we were busy (it retransmits every 50 ms). Given to
  // Mbed TLS it would be taken as "the client reconnects" and reset the
  // session. A new call in WebRTC is a new PeerConnection anyway.
  if (state_ == State::Connected && is_client_hello(data, len)) {
    stats_.dropped_after_handshake++;
    return;
  }
  if (state_ == State::Connecting && datagrams_logged_ < 24) {
    datagrams_logged_++;
    log("dtls: <- " + describe_datagram(data, len) + "  (" + std::to_string(len) + " bytes)");
  }
  inbox_.emplace_back(data, data + len);
  pump(false);
}

void Transport::close() {
  if (state_ == State::Connected) {
    log("dtls: sending close_notify");
    mbedtls_ssl_close_notify(&impl_->ssl);
  }
  if (timer_) loop_.cancel_timer(timer_);
  timer_ = 0;
  timer_set_ = false;
  if (state_ == State::New || state_ == State::Connecting || state_ == State::Connected) set_state(State::Closed);
}

// ---------------------------------------------------------------------------
// The pump: let Mbed TLS do all it can with what has arrived
// ---------------------------------------------------------------------------

void Transport::pump(bool timer_fired) {
  std::shared_ptr<bool> alive = alive_;
  mbedtls_ssl_context* ssl = &impl_->ssl;
  // Each round either consumes a datagram, (re)sends a flight, or stops. The
  // bound only guards against a library surprise.
  for (int round = 0; round < 64; round++) {
    if (state_ == State::Connecting) {
      int rc = mbedtls_ssl_handshake(ssl);
      if (rc == 0) {
        handshake_done();
        if (!*alive) return;
        continue;  // datagrams that came with the last flight go to read()
      }
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
        // After a timeout the library resends WITHOUT reading: go round again
        // while datagrams are waiting.
        if (inbox_.empty()) return;
        continue;
      }
      if (rc == MBEDTLS_ERR_SSL_HELLO_VERIFY_REQUIRED) {
        // We just sent a HelloVerifyRequest. Mbed TLS wants a clean context
        // for the second ClientHello (which carries the cookie); the reset
        // keeps the configuration, the callbacks and the inbox, but forgets
        // the client id.
        stats_.hello_verify_requests++;
        log("dtls: HelloVerifyRequest sent: the client must come back with the cookie");
        mbedtls_ssl_session_reset(ssl);
        mbedtls_ssl_set_client_transport_id(ssl, reinterpret_cast<const uint8_t*>(client_id_.data()),
                                            client_id_.size());
        continue;
      }
      if (rc == MBEDTLS_ERR_SSL_TIMEOUT)
        return fail("no answer: the handshake timed out (" + std::to_string(stats_.timeouts) + " timeouts)");
      if (rc == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
        int a = mbedtls_ssl_get_fatal_alert(ssl);
        return fail(std::string("the peer sent a fatal alert: ") + alert_name(a) + " (" + std::to_string(a) + ")");
      }
      if (!error_.empty()) return fail(error_);  // the fingerprint check said why
      return fail("handshake error " + hex_error(rc));
    }

    if (state_ != State::Connected) return;
    // After the handshake. Nothing to read and no timer: done.
    if (inbox_.empty() && !timer_fired) return;
    timer_fired = false;
    uint8_t buf[1500];
    int rc = mbedtls_ssl_read(ssl, buf, sizeof buf);
    if (rc >= 0) {  // 0: an empty record, which TLS allows — not a close
      if (rc > 0) log("dtls: " + std::to_string(rc) + " bytes of application data (used by the data channel, a later step)");
      continue;
    }
    if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
      if (inbox_.empty()) return;
      continue;
    }
    if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
      log("dtls: the peer closed the connection (close_notify)");
      if (timer_) loop_.cancel_timer(timer_);
      timer_ = 0;
      return set_state(State::Closed);
    }
    if (rc == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
      int a = mbedtls_ssl_get_fatal_alert(ssl);
      return fail(std::string("the peer sent a fatal alert: ") + alert_name(a) + " (" + std::to_string(a) + ")");
    }
    return fail("read error " + hex_error(rc));
  }
}

void Transport::handshake_done() {
  mbedtls_ssl_context* ssl = &impl_->ssl;
  // OPTIONAL lets a peer finish without showing a certificate. WebRTC
  // requires one on both sides (RFC 8827 §6.5): no certificate, no fingerprint
  // match, no connection.
  if (!peer_cert_seen_ || !fingerprint_ok_) {
    mbedtls_ssl_send_alert_message(ssl, MBEDTLS_SSL_ALERT_LEVEL_FATAL, MBEDTLS_SSL_ALERT_MSG_ACCESS_DENIED);
    return fail("the peer finished the handshake without showing a certificate");
  }
  result_.version = mbedtls_ssl_get_version(ssl);
  result_.cipher_suite = mbedtls_ssl_get_ciphersuite(ssl);
  mbedtls_dtls_srtp_info srtp;
  mbedtls_ssl_get_dtls_srtp_negotiation_result(ssl, &srtp);
  result_.srtp_profile = srtp.MBEDTLS_PRIVATE(chosen_dtls_srtp_profile);
  result_.handshake_ms = platform::now_ms() - started_ms_;
  // A handshake without an agreed SRTP profile gives no media keys: Chrome
  // would report "connected" and then never send or accept a video packet.
  // Say so now (RFC 8827 §6.5: DTLS-SRTP MUST be used for media).
  if (config_.require_srtp && result_.srtp_profile == MBEDTLS_TLS_SRTP_UNSET) {
    mbedtls_ssl_send_alert_message(ssl, MBEDTLS_SSL_ALERT_LEVEL_FATAL, MBEDTLS_SSL_ALERT_MSG_HANDSHAKE_FAILURE);
    return fail("the handshake finished without an agreed SRTP profile (use_srtp, RFC 5764): no keys for media");
  }
  if (result_.srtp_profile != MBEDTLS_TLS_SRTP_UNSET && !export_keys()) {
    mbedtls_ssl_send_alert_message(ssl, MBEDTLS_SSL_ALERT_LEVEL_FATAL, MBEDTLS_SSL_ALERT_MSG_INTERNAL_ERROR);
    return fail(error_);
  }
  impl_->wipe_master();  // the SRTP keys are all we need from it

  char profile[16];
  std::snprintf(profile, sizeof profile, "0x%04x", result_.srtp_profile);
  log("dtls: CONNECTED in " + std::to_string(result_.handshake_ms) + " ms: " + result_.version + ", " +
      result_.cipher_suite + ", SRTP profile " + profile +
      (result_.srtp_profile == MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80 ? " (AES128_CM_HMAC_SHA1_80)" : " (none)") +
      ", " + std::to_string(stats_.timeouts) + " retransmission timeout(s)");
  set_state(State::Connected);
}

// RFC 5764 §4.2: the SRTP keys come from the same master secret as DTLS's own
// keys, with their own label, so the two sets have nothing in common.
bool Transport::export_keys() {
  Impl& m = *impl_;
  if (!m.have_master) {
    error_ = "no master secret was handed over: cannot make the SRTP keys";
    return false;
  }
  if (!m.master_prf_sha256) {
    error_ = "the handshake used a PRF other than SHA-256: cannot make the SRTP keys";
    return false;
  }
  std::string why;
  if (!export_srtp_keys(result_.srtp_profile, m.master, sizeof m.master, m.client_random, m.server_random, srtp_keys_,
                        &why)) {
    error_ = "SRTP key export: " + why;
    return false;
  }
  const SrtpProfile* p = find_srtp_profile(result_.srtp_profile);
  result_.srtp_keys_check = srtp_keys_.check_value();
  log("dtls: SRTP keys made: PRF(master secret, \"EXTRACTOR-dtls_srtp\", client_random + server_random) = " +
      std::to_string(2 * (p->key_len + p->salt_len)) + " bytes = 2 x " + std::to_string(p->key_len) + " key + 2 x " +
      std::to_string(p->salt_len) + " salt; we send with the " + role_name(config_.role) +
      " half; check value " + result_.srtp_keys_check);
  return true;
}

// Mbed TLS calls this in the middle of the handshake, as soon as it has made
// the master secret (after ClientKeyExchange, before Finished). The handshake
// may still fail after this, so we only keep the inputs here.
void Transport::on_export_keys_for_mbedtls(int type, const uint8_t* secret, size_t len, const uint8_t* client_random,
                                           const uint8_t* server_random, int prf_type) {
  if (type != MBEDTLS_SSL_KEY_EXPORT_TLS12_MASTER_SECRET || len != sizeof impl_->master) return;
  Impl& m = *impl_;
  std::memcpy(m.master, secret, len);
  std::memcpy(m.client_random, client_random, 32);
  std::memcpy(m.server_random, server_random, 32);
  m.have_master = true;
  m.master_prf_sha256 = prf_type == MBEDTLS_SSL_TLS_PRF_SHA256;
  log("dtls: master secret made (48 bytes, from the ECDHE result): kept until the Finished messages are checked");
}

bool Transport::holds_master_secret() const { return impl_->have_master; }

void Transport::fail(const std::string& why) {
  if (state_ == State::Failed || state_ == State::Closed) return;
  error_ = why;
  impl_->wipe_master();
  srtp_keys_.wipe();
  if (timer_) loop_.cancel_timer(timer_);
  timer_ = 0;
  timer_set_ = false;
  log("dtls: FAILED: " + why);
  set_state(State::Failed);
}

void Transport::set_state(State s) {
  if (state_ == s) return;
  state_ = s;
  if (on_state) on_state(s);
}

// ---------------------------------------------------------------------------
// Callbacks from Mbed TLS
// ---------------------------------------------------------------------------

int Transport::on_send_for_mbedtls(const uint8_t* data, size_t len) {
  stats_.datagrams_out++;
  if (is_server_hello(data, len)) sent_server_hello_ = true;
  if (state_ == State::Connecting && datagrams_logged_ < 24) {
    datagrams_logged_++;
    log("dtls: -> " + describe_datagram(data, len) + "  (" + std::to_string(len) + " bytes)");
  }
  bool sent = send_packet && send_packet(data, len);
  if (!sent && state_ == State::Connecting) log("dtls: (that datagram could not be sent; the timer will resend it)");
  // Never report an error: for a datagram protocol a refused send is a lost
  // packet, and Mbed TLS treats any error here as fatal.
  return int(len);
}

int Transport::on_recv_for_mbedtls(uint8_t* buf, size_t len) {
  // DTLS: one call = one whole datagram (a record never spans two).
  if (inbox_.empty()) return MBEDTLS_ERR_SSL_WANT_READ;
  Bytes d = std::move(inbox_.front());
  inbox_.pop_front();
  size_t n = d.size() < len ? d.size() : len;
  std::memcpy(buf, d.data(), n);
  return int(n);
}

// Mbed TLS's timer contract (ssl.h, mbedtls_ssl_set_timer_t): "start a timer
// with an intermediate and a final delay; fin_ms = 0 cancels it". It asks
// later, through get_timer, which of them has passed. We also put a timer on
// the event loop, so that when the final delay passes somebody calls the
// library — which then resends its flight.
void Transport::on_set_timer_for_mbedtls(uint32_t int_ms, uint32_t fin_ms) {
  if (timer_) loop_.cancel_timer(timer_);
  timer_ = 0;
  timer_set_ = fin_ms != 0;
  if (!timer_set_) return;
  timer_start_ms_ = platform::now_ms();
  timer_int_ms_ = int_ms;
  timer_fin_ms_ = fin_ms;
  std::weak_ptr<bool> alive = alive_;
  timer_ = loop_.add_timer(fin_ms, [this, alive] {
    auto a = alive.lock();
    if (!a || !*a) return;
    timer_ = 0;
    if (state_ == State::Connecting) {
      stats_.timeouts++;
      log("dtls: no answer within " + std::to_string(timer_fin_ms_) + " ms");  // the library now resends, or gives up
    }
    pump(true);
  });
}

int Transport::on_get_timer_for_mbedtls() {
  if (!timer_set_) return -1;  // cancelled
  int64_t elapsed = platform::now_ms() - timer_start_ms_;
  if (timer_ == 0 || elapsed >= int64_t(timer_fin_ms_)) return 2;  // the final delay has passed
  if (elapsed >= int64_t(timer_int_ms_)) return 1;
  return 0;
}

int Transport::on_verify_for_mbedtls(const uint8_t* der, size_t len, int depth, uint32_t* flags) {
  // Called for each certificate of the chain the peer sent, deepest first.
  // A WebRTC peer sends one self-signed certificate: depth 0 only.
  if (depth != 0) {
    *flags = 0;
    return 0;
  }
  peer_cert_seen_ = true;
  Sha256::Digest seen;
  if (!Sha256::hash(der, len, seen)) {
    error_ = "could not hash the peer's certificate";
    return MBEDTLS_ERR_X509_FATAL_ERROR;
  }
  if (seen != config_.remote_fingerprint) {
    // A fatal error here makes the library send an access_denied alert and
    // stop. (Not BAD_CERTIFICATE: in OPTIONAL mode the library would let that pass.)
    error_ = "the peer's certificate does not match the fingerprint in its SDP: got " +
             format_fingerprint(seen.data(), seen.size()) + ", SDP says " +
             format_fingerprint(config_.remote_fingerprint.data(), config_.remote_fingerprint.size());
    log("dtls: " + error_);
    return MBEDTLS_ERR_X509_FATAL_ERROR;
  }
  fingerprint_ok_ = true;
  log("dtls: the peer's certificate matches a=fingerprint from its SDP (" + std::to_string(len) + " bytes, sha-256 " +
      format_fingerprint(seen.data(), 4) + ":...)");
  // "Not signed by anyone we trust", "not valid yet" ...: irrelevant here.
  *flags = 0;
  return 0;
}

// ---------------------------------------------------------------------------
// describe_datagram
// ---------------------------------------------------------------------------

static const char* handshake_name(uint8_t t) {
  switch (t) {
    case 0: return "HelloRequest";
    case 1: return "ClientHello";
    case 2: return "ServerHello";
    case 3: return "HelloVerifyRequest";
    // A server that offers session resumption (RFC 5077) sends it before its
    // Finished. OpenSSL does; Chrome and we do not (every call is a full handshake).
    case 4: return "NewSessionTicket";
    case 11: return "Certificate";
    case 12: return "ServerKeyExchange";
    case 13: return "CertificateRequest";
    case 14: return "ServerHelloDone";
    case 15: return "CertificateVerify";
    case 16: return "ClientKeyExchange";
    case 20: return "Finished";
    default: return nullptr;
  }
}

static uint32_t be24(const uint8_t* p) { return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2]; }

std::string describe_datagram(const uint8_t* data, size_t len) {
  // A datagram holds one or more records:
  //   record    type(1) version(2) epoch(2) sequence(6) length(2) | fragment
  //   handshake msg_type(1) length(3) message_seq(2) fragment_offset(3) fragment_length(3) | body
  std::string out;
  size_t pos = 0;
  while (pos + 13 <= len) {
    const uint8_t* r = data + pos;
    uint16_t epoch = uint16_t(r[3] << 8 | r[4]);
    size_t rlen = size_t(r[11] << 8 | r[12]);
    if (pos + 13 + rlen > len) break;
    const uint8_t* body = r + 13;
    std::string item;
    if (epoch != 0) {
      const char* what = r[0] == 22 ? "handshake" : r[0] == 21 ? "alert" : r[0] == 23 ? "application data" : "record";
      item = std::string("[encrypted ") + what + ", epoch " + std::to_string(epoch) + "]";
    } else if (r[0] == 20) {
      item = "ChangeCipherSpec";
    } else if (r[0] == 21 && rlen >= 2) {
      item = std::string(body[0] == 2 ? "fatal" : "warning") + " alert " + alert_name(body[1]);
    } else if (r[0] == 22 && rlen >= 12) {
      const char* name = handshake_name(body[0]);
      item = name ? name : "handshake " + std::to_string(body[0]);
      uint32_t total = be24(body + 1), offset = be24(body + 6), frag = be24(body + 9);
      if (frag < total)
        item += " (bytes " + std::to_string(offset) + ".." + std::to_string(offset + frag) + " of " +
                std::to_string(total) + ")";
    } else {
      item = "record type " + std::to_string(r[0]);
    }
    out += (out.empty() ? "" : " + ") + item;
    pos += 13 + rlen;
  }
  if (out.empty()) out = "not DTLS records";
  return out;
}

}  // namespace wr::dtls
