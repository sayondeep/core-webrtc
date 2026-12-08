// session.h — Step C1.19a: one TLS connection, sans I/O (RFC 8446, TLS 1.3).
//
// TLS turns a byte stream anybody on the path can read and change into one
// only the two ends can: the handshake agrees on keys (ECDHE: a fresh key pair
// on each side, so a key stolen later opens no recorded traffic — "forward
// secrecy"), proves the server is the name we asked for (its certificate chain
// up to a root we trust), and — when asked — proves who the client is (its own
// certificate: "mutual TLS"). After that every byte travels in RECORDS:
// encrypted and authenticated (AES-GCM), at most 16 KB of data each.
//
//   client                                               server
//   ClientHello: versions, key share (P-256),  ───────►
//     ALPN "h2", SNI "ingest.example.com"
//                                              ◄───────  ServerHello: its key share
//                                                        — from here on, encrypted —
//                                                        EncryptedExtensions: ALPN "h2"
//                                                        CertificateRequest (mutual TLS)
//                                                        Certificate: server chain
//                                                        CertificateVerify: signature
//                                                        Finished
//   Certificate: our chain (or empty)          ───────►
//   CertificateVerify: our key's signature
//   Finished
//   application data (HTTP/2) ⇄ application data
//
// One round trip. Note the order: the client is done after ITS Finished — it
// learns the server refused its certificate only from the alert that follows
// (on_failed after on_connected).
//
// SANS I/O, like http2::Connection: records come in through receive(), the
// plaintext goes out through on_data; plaintext goes in through write(), the
// records come out of take_output(). No socket, no thread, no clock — the same
// object works over a TCP socket, in a unit test, or on a chip whose network
// is on another chip.
//
// The rules, for every user (the library is the mechanism; a profile — Matter,
// or any other ecosystem — is policy on top):
//   - the SERVER is always checked: its chain must end in one of `trust_roots`,
//     its certificate must name `server_name` (DNS name or IP address), and the
//     dates must hold. There is no switch to turn that off.
//   - the CLIENT's certificate is optional: sent when an identity is given and
//     the server asks. Matter makes it mandatory in its adapter; others may log
//     in with an HTTP Authorization header instead (DASH-IF §5.2).
//   - TLS 1.3 by default (Matter: "SHALL NOT support any earlier version");
//     `min_version = tls1_2` opens 1.2 for servers that need it (DASH-IF names
//     Mozilla's intermediate profile), with ECDHE cipher suites only.
//   - key exchange is always ephemeral (no PSK-only resumption): forward secrecy.
//   - ALPN: when a list is given, the peer must agree on one of them.
//
// Memory: records we send are at most 4 KB (the P4's out buffer, and the size
// the earlier ESP port found lwIP + SDIO can take); records we receive may be
// 16 KB, the most a server may send. The peer's certificate is not kept after
// the handshake: its fingerprint and subject are taken while it is checked.

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::tls {

enum class Role { client, server };
enum class Version { tls1_2, tls1_3 };

// A private key: DER bytes (PKCS#8, SEC1 or PKCS#1 — tests and tools), or a key
// PSA already holds (`psa_key_id`, e.g. made on the device for a signing
// request): then the private key never exists as bytes we hold.
struct PrivateKey {
  Bytes der;
  uint32_t psa_key_id = 0;
};

// Who we are: our certificate (DER), the intermediates up to (not including)
// the root, and the key that matches the certificate.
struct Identity {
  Bytes certificate;
  std::vector<Bytes> intermediates;
  PrivateKey key;
};

// A server asking for client certificates: not at all, or asking — a client
// without one goes on (optional), or the handshake fails (required). A
// certificate that is SHOWN must always check out, in either mode.
enum class ClientAuth { none, optional, required };

struct Config {
  Role role = Role::client;
  std::string server_name;          // client: SNI and the name checked (DNS name or IP address)
  std::vector<Bytes> trust_roots;   // client: roots for the server; server: roots for client certificates
  std::optional<Identity> identity; // server: required; client: optional
  std::vector<std::string> alpn;    // client: offered, in order; server: accepted, in order
  Version min_version = Version::tls1_3;
  Version max_version = Version::tls1_3;
  ClientAuth client_auth = ClientAuth::none;  // server only
  // Server only: send a TLS 1.3 session ticket after the handshake, as most servers do (Python's
  // ssl in connectedhomeip's push_av_server, OpenSSL, nginx). Our clients never resume a session;
  // this lets tests check they get through one (C1.25: on the P4 one stopped the uploads).
  bool issue_tickets = false;
  // Client, for tests only: also offer TLS 1.3's PSK key-exchange modes. An mbedTLS server sends
  // tickets only to clients that do (OpenSSL and Python's ssl send them anyway). We never resume:
  // without it the ClientHello offers a fresh (EC)DHE exchange only.
  bool offer_psk_modes = false;
};

// What the handshake agreed, and who the peer is.
struct Peer {
  std::string version;       // "TLSv1.3"
  std::string cipher_suite;  // "TLS1-3-AES-128-GCM-SHA256"
  std::string alpn;          // "" if none agreed
  bool has_certificate = false;
  std::array<uint8_t, 32> fingerprint{};  // SHA-256 of the leaf's DER (Matter's certificate fingerprint)
  std::string subject;       // "CN=camera-1, O=..."
};

enum class Failure {
  config,          // our own settings: an unreadable key or certificate, no server name
  certificate,     // the peer's certificate did not check out (untrusted, name, dates)
  no_certificate,  // a certificate was required and none came (or the server required ours)
  alpn,            // no protocol both sides speak
  version,         // no TLS version both sides speak
  alert,           // the peer stopped with another fatal alert
  protocol,        // bytes that are not TLS, or another library error
};
const char* failure_name(Failure f);

class Session {
 public:
  struct Events {
    std::function<void(const Peer&)> on_connected;
    std::function<void(const uint8_t* data, size_t size)> on_data;
    std::function<void(Failure, const std::string& why)> on_failed;
    std::function<void()> on_closed;  // the peer's close_notify: no more data will come
  };

  Session(Config config, Events events);
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // Client: the ClientHello goes to the output. Server: waits for one.
  // False: the configuration is unusable (and why) — nothing was sent.
  bool start(std::string* error = nullptr);
  // Bytes from the network, any amount, split anywhere.
  void receive(const uint8_t* data, size_t size);
  // Plaintext to send. Before the handshake is done it waits, and goes out
  // right after it. False after a failure or close.
  bool write(const uint8_t* data, size_t size);
  // close_notify: "I send no more". The peer's data may still arrive.
  void close();

  Bytes take_output();
  bool has_output() const { return !out_.empty(); }
  size_t output_size() const { return out_.size(); }

  bool connected() const { return state_ == State::connected; }
  bool failed() const { return state_ == State::failed; }
  bool closed_by_peer() const { return peer_closed_; }
  const Peer& peer() const { return peer_; }

  // Hooks for the library's callbacks (not for users).
  int on_send(const uint8_t* data, size_t size);
  int on_recv(uint8_t* buf, size_t size);
  int on_verify(const uint8_t* der, size_t size, int depth, uint32_t* flags, const std::string& subject);

 private:
  enum class State { idle, handshaking, connected, failed, closed };
  void pump();
  void handshake_done();
  void fail(Failure f, const std::string& why);
  bool flush_pending();
  Failure from_error(int rc, std::string* why);

  struct Impl;
  std::unique_ptr<Impl> impl_;
  Config config_;
  Events ev_;
  State state_ = State::idle;
  Bytes in_;          // received, not yet read by the library
  size_t in_at_ = 0;
  Bytes out_;         // records for the network
  Bytes pending_;     // plaintext written before the handshake finished
  uint32_t verify_flags_ = 0;  // every certificate of the peer's chain, ORed
  bool peer_closed_ = false;
  bool connected_once_ = false;
  bool data_received_ = false;
  Peer peer_;
  // The last bytes handed to the library, as they came from the network (C1.25c: a refused
  // record is printed next to them).
  std::array<uint8_t, 48> last_in_{};
  size_t last_in_n_ = 0;
};

// Why a certificate did not check out, in words, from mbedTLS's verify flags.
// `now_unix` decides between "not valid yet" and "the clock is not set": a
// device whose clock still says 1970 finds every certificate not yet valid —
// Matter refuses to start a transport before the time is known (InvalidTime).
std::string describe_verify_flags(uint32_t flags, int64_t now_unix);

// DER certificates from PEM text ("-----BEGIN CERTIFICATE-----" blocks), in order.
std::vector<Bytes> certificates_from_pem(const std::string& pem);
// The DER of the first PEM block with this label ("PRIVATE KEY", "EC PRIVATE KEY" ...); empty if none.
Bytes der_from_pem(const std::string& pem, const std::string& label_suffix);

}  // namespace wr::tls
