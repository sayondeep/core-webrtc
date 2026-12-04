// dtls/transport.h — the DTLS handshake over the ICE path (Step 20).
//
// After ICE, the browser and the camera can exchange packets, but anyone on
// the path can read them. DTLS (RFC 6347: TLS for datagrams) gives the two
// ends a shared secret that nobody else has, and proves to each that the other
// is the peer whose fingerprint came in the SDP (Step 19). From that secret
// come the SRTP keys that encrypt the media (Step 21, srtp_keys() below).
//
// WHO STARTS. The SDP line a=setup decides (RFC 8842):
//
//     offer a=setup:actpass  ("you choose")  ->  answer a=setup:active   the answerer is the CLIENT
//                                            ->  answer a=setup:passive  the answerer is the SERVER
//
//   Chrome offers, we answer "active": we are the client, we send ClientHello.
//   We offer, Chrome answers "active": Chrome is the client, we are the server.
//
// THE HANDSHAKE (DTLS 1.2, full, both sides show a certificate). One "flight"
// is everything one side sends before waiting for the other:
//
//     client                                              server
//  1  ClientHello                       ─────────────►
//  2                                    ◄─────────────   HelloVerifyRequest (cookie)
//  3  ClientHello + cookie              ─────────────►
//  4                                    ◄─────────────   ServerHello, Certificate,
//                                                         ServerKeyExchange (signed ECDHE share),
//                                                         CertificateRequest, ServerHelloDone
//  5  Certificate, ClientKeyExchange,   ─────────────►
//     CertificateVerify (signature),
//     ChangeCipherSpec, Finished
//  6                                    ◄─────────────   ChangeCipherSpec, Finished
//
//   - ECDHE: each side's "key exchange" message carries a fresh public curve
//     point; both compute the same shared secret from them.
//   - The certificate's private key signs: ServerKeyExchange on the server,
//     CertificateVerify on the client. That signature, plus the fingerprint
//     check below, is what stops a man in the middle.
//   - Finished: a MAC over every handshake message, under the new keys. Any
//     change on the way makes it fail.
//
// THE COOKIE (flights 2-3). A server that did expensive work for every
// ClientHello could be made to do it for forged source addresses. So its
// first answer is cheap: a cookie (an HMAC over the client's address), which
// the client must echo. In WebRTC, ICE has already proved the address with a
// signed check, so this adds little; libwebrtc's server does not send one.
// We do (as RFC 6347 describes), and it can be switched off.
//
// LOST PACKETS. UDP may drop any flight. Each side keeps its last flight and
// sends it again when the timer runs out: 1 s, then 2 s, 4 s ... (RFC 6347
// §4.2.4). Chrome starts at 50 ms. The timer runs on our event loop.
//
// THE FINGERPRINT. The library hands us the peer's certificate during the
// handshake. We hash its DER bytes with SHA-256 and compare with the remote
// a=fingerprint. Equal: accept it, even though nobody signed it but itself.
// Different: abort with a fatal alert. The names and dates inside are ignored
// (RFC 8122 §5, RFC 8827 §6.5).
//
// This class knows nothing about ICE or sockets: it is fed whole datagrams
// (receive) and hands whole datagrams to send_packet. The owner wires those
// to the ICE agent.

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>

#include "core/bytes.h"
#include "core/loop.h"
#include "crypto/sha256.h"
#include "dtls/certificate.h"
#include "dtls/srtp_keys.h"

namespace wr::dtls {

enum class Role { Client, Server };
enum class State { New, Connecting, Connected, Failed, Closed };

const char* role_name(Role r);
const char* state_name(State s);

class Transport {
 public:
  struct Config {
    Role role = Role::Client;
    std::shared_ptr<Certificate> certificate;  // ours; kept alive as long as the transport
    Sha256::Digest remote_fingerprint{};       // from the remote SDP (a=fingerprint:sha-256)
    bool cookies = true;                       // server: send a HelloVerifyRequest first
    // use_srtp (RFC 5764): offer it, and refuse a handshake that ends without
    // an agreed profile. Both on for media; off only in tests (or, one day, a
    // data-channel-only session).
    bool offer_srtp = true;
    bool require_srtp = true;
    uint16_t mtu = 1200;                       // largest datagram we send (Chrome uses 1200 too)
    // Retransmission timer: first wait, doubled after each timeout up to the
    // maximum; past the maximum the handshake has failed. RFC 6347 values;
    // tests shorten them.
    uint32_t timeout_min_ms = 1000;
    uint32_t timeout_max_ms = 60000;
  };

  // What came out of a successful handshake, for logs and tests.
  struct Result {
    std::string version;        // "DTLSv1.2"
    std::string cipher_suite;   // "TLS-ECDHE-ECDSA-WITH-AES-128-GCM-SHA256"
    uint16_t srtp_profile = 0;  // 0x0001 = SRTP_AES128_CM_HMAC_SHA1_80 (RFC 5764 §4.1.2); 0 = none agreed
    int64_t handshake_ms = 0;   // from start() to done
    // A short check value of the SRTP keys (SrtpKeys::check_value): equal on
    // both ends when they hold the same keys; tells nothing about the keys.
    std::string srtp_keys_check;
  };

  // Counters, for logs and tests.
  struct Stats {
    int datagrams_in = 0, datagrams_out = 0;
    int dropped_before_start = 0;  // early datagrams beyond the buffer
    int dropped_before_hello = 0;     // server: anything but a ClientHello before we answered
    int dropped_after_handshake = 0;  // stray ClientHello copies (see receive())
    int hello_verify_requests = 0;    // server: cookies handed out
    int timeouts = 0;                 // our timer ran out: we sent our flight again
  };

  Transport(EventLoop& loop, Config config);
  ~Transport();
  Transport(const Transport&) = delete;
  Transport& operator=(const Transport&) = delete;

  // Wiring, set before start(). send_packet returns false if the packet could
  // not be sent (e.g. no ICE pair yet): for DTLS that is just a lost packet,
  // and the retransmission timer covers it.
  std::function<bool(const uint8_t*, size_t)> send_packet;
  std::function<void(State)> on_state;
  std::function<void(const std::string&)> on_log;

  // Begin: the client sends its ClientHello, the server starts reading what
  // has arrived. Call when the ICE path can carry packets (a pair is
  // selected). client_id: the server binds its cookie to it — the remote
  // address of that pair.
  void start(const std::string& client_id = "");

  // One datagram from the peer (a DTLS packet, as sorted by the ICE agent).
  // Before start() a few are kept: Chrome sends its ClientHello as soon as
  // ITS ICE check succeeded, which can be before our side selected a pair.
  void receive(const uint8_t* data, size_t len);

  // Tell the peer we are done (close_notify alert), if the handshake finished.
  void close();

  Role role() const { return config_.role; }
  State state() const { return state_; }
  const Result& result() const { return result_; }
  const Stats& stats() const { return stats_; }
  const std::string& error() const { return error_; }  // why it failed

  // The SRTP master keys and salts (RFC 5764 §4.2), once Connected with an
  // agreed SRTP profile; empty() before that. Step 22's SRTP uses them.
  const SrtpKeys& srtp_keys() const { return srtp_keys_; }
  // The same, by direction: we encrypt what we send with srtp_outgoing() and
  // decrypt what the peer sends with srtp_incoming(). For the DTLS client
  // outgoing = the client half, for the server the server half.
  const SrtpKeys::Direction& srtp_outgoing() const {
    return config_.role == Role::Client ? srtp_keys_.client : srtp_keys_.server;
  }
  const SrtpKeys::Direction& srtp_incoming() const {
    return config_.role == Role::Client ? srtp_keys_.server : srtp_keys_.client;
  }
  // For tests: true while the master secret is held — from the moment Mbed
  // TLS makes it until the handshake ends either way (then it is wiped).
  bool holds_master_secret() const;

  static constexpr size_t kMaxEarlyDatagrams = 8;

  // Called by Mbed TLS through plain C trampolines (transport.cpp); not for other use.
  int on_send_for_mbedtls(const uint8_t* data, size_t len);
  int on_recv_for_mbedtls(uint8_t* buf, size_t len);
  void on_set_timer_for_mbedtls(uint32_t int_ms, uint32_t fin_ms);
  int on_get_timer_for_mbedtls();
  int on_verify_for_mbedtls(const uint8_t* der, size_t len, int depth, uint32_t* flags);
  void on_export_keys_for_mbedtls(int type, const uint8_t* secret, size_t len, const uint8_t* client_random,
                                  const uint8_t* server_random, int prf_type);

 private:
  struct Impl;  // the Mbed TLS objects, kept out of this header

  void setup();
  void pump(bool timer_fired);
  void handshake_done();
  bool export_keys();
  void fail(const std::string& why);
  void set_state(State s);
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }


  EventLoop& loop_;
  Config config_;
  std::unique_ptr<Impl> impl_;
  State state_ = State::New;
  bool started_ = false;
  bool sent_server_hello_ = false;
  std::string client_id_;
  std::deque<Bytes> inbox_;  // datagrams waiting for Mbed TLS
  // Timer state (Mbed TLS asks "has the final delay passed?").
  EventLoop::TimerId timer_ = 0;
  int64_t timer_start_ms_ = 0;
  uint32_t timer_int_ms_ = 0, timer_fin_ms_ = 0;
  bool timer_set_ = false;
  // The peer's certificate.
  bool peer_cert_seen_ = false;
  bool fingerprint_ok_ = false;
  int64_t started_ms_ = 0;
  Result result_;
  SrtpKeys srtp_keys_;
  Stats stats_;
  std::string error_;
  int datagrams_logged_ = 0;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);  // see the timer callback
};

// One line per datagram for the log: every DTLS record in it, e.g.
//   "ServerHello + Certificate + ServerKeyExchange + CertificateRequest + ServerHelloDone"
//   "ChangeCipherSpec + [encrypted handshake, epoch 1]"
// Records of epoch 0 are plain text; from epoch 1 on they are encrypted.
std::string describe_datagram(const uint8_t* data, size_t len);

}  // namespace wr::dtls
