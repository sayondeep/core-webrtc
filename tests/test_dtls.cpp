// Step 20 — the DTLS handshake (RFC 6347), our client against our server.
// Step 21 — the SRTP keys both ends make from it (RFC 5764 §4.2).
// Step 22 — media through two connected PeerConnections: SRTP with those keys.
//
// The two transports talk through the event loop, the way two machines would:
// a datagram sent now arrives a moment later, and the test may drop any of them.

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"
#include "dtls/certificate.h"
#include "dtls/transport.h"
#include "pc/local_streamer.h"
#include "pc/peer_connection.h"
#include "test.h"

using namespace wr;
using dtls::Role;
using dtls::State;
using dtls::Transport;

namespace {  // test helpers: names private to this file (test_pc.cpp has its own Call)

struct TwoEnds {
  EventLoop loop;
  std::shared_ptr<dtls::Certificate> client_cert = dtls::Certificate::generate();
  std::shared_ptr<dtls::Certificate> server_cert = dtls::Certificate::generate();
  std::unique_ptr<Transport> client, server;
  std::vector<std::string> log;
  std::vector<Bytes> from_client, from_server;  // every datagram, delivered or not
  // Drop rules: return true to lose the n-th datagram (counting from 0) of that side.
  std::function<bool(int)> drop_from_client = [](int) { return false; };
  std::function<bool(int)> drop_from_server = [](int) { return false; };
  bool server_answers = true;  // false: the server is not there at all

  Transport::Config config(Role role) {
    Transport::Config c;
    c.role = role;
    c.certificate = role == Role::Client ? client_cert : server_cert;
    c.remote_fingerprint = (role == Role::Client ? server_cert : client_cert)->fingerprint();
    c.timeout_min_ms = 50;  // short, so lost flights do not slow the tests down
    c.timeout_max_ms = 2000;
    return c;
  }

  void make(Transport::Config cc, Transport::Config sc) {
    client = std::make_unique<Transport>(loop, cc);
    server = std::make_unique<Transport>(loop, sc);
    client->on_log = [this](const std::string& s) { log.push_back("C " + s); };
    server->on_log = [this](const std::string& s) { log.push_back("S " + s); };
    client->send_packet = [this](const uint8_t* d, size_t n) {
      from_client.emplace_back(d, d + n);
      int index = int(from_client.size()) - 1;
      if (!server_answers || drop_from_client(index)) return true;  // sent, and lost on the way
      Bytes copy(d, d + n);
      loop.add_timer(1, [this, copy] {
        if (server) server->receive(copy.data(), copy.size());
      });
      return true;
    };
    server->send_packet = [this](const uint8_t* d, size_t n) {
      from_server.emplace_back(d, d + n);
      int index = int(from_server.size()) - 1;
      if (drop_from_server(index)) return true;
      Bytes copy(d, d + n);
      loop.add_timer(1, [this, copy] {
        if (client) client->receive(copy.data(), copy.size());
      });
      return true;
    };
  }

  void run(int ms = 1500) {
    server->start("127.0.0.1:5000");
    client->start();
    run_loop(ms);
  }
  void run_loop(int ms) {
    // Stop early once both ends have settled.
    std::function<void()> check = [&] {
      bool settled = [&](const Transport& t) { return t.state() != State::Connecting && t.state() != State::New; }(*client) &&
                     (!server || server->state() != State::Connecting);
      if (settled) return loop.stop();
      loop.add_timer(5, check);
    };
    loop.add_timer(5, check);
    loop.add_timer(ms, [&] { loop.stop(); });
    loop.run();
  }
  bool logged(const std::string& part) const {
    for (const std::string& l : log)
      if (l.find(part) != std::string::npos) return true;
    return false;
  }
};

}  // namespace

TEST(dtls_client_and_server_complete_the_handshake) {
  TwoEnds t;
  t.make(t.config(Role::Client), t.config(Role::Server));
  t.run();
  CHECK(t.client->state() == State::Connected);
  CHECK(t.server->state() == State::Connected);
  CHECK_EQ(t.client->result().version, std::string("DTLSv1.2"));
  CHECK_EQ(t.client->result().cipher_suite, std::string("TLS-ECDHE-ECDSA-WITH-AES-128-GCM-SHA256"));
  CHECK_EQ(t.server->result().cipher_suite, t.client->result().cipher_suite);
  // use_srtp agreed on both sides: AES128_CM_HMAC_SHA1_80 (RFC 5764 §4.1.2)
  CHECK_EQ(int(t.client->result().srtp_profile), 1);
  CHECK_EQ(int(t.server->result().srtp_profile), 1);
  // One cookie round: ClientHello, HelloVerifyRequest, ClientHello + cookie.
  CHECK_EQ(t.server->stats().hello_verify_requests, 1);
  CHECK(t.logged("S dtls: -> HelloVerifyRequest"));
  CHECK(t.logged("C dtls: <- ServerHello + Certificate + ServerKeyExchange + CertificateRequest + ServerHelloDone"));
  CHECK(t.logged("C dtls: -> Certificate + ClientKeyExchange + CertificateVerify + ChangeCipherSpec + [encrypted handshake, epoch 1]"));
  CHECK(t.logged("S dtls: the peer's certificate matches a=fingerprint"));
  CHECK(t.logged("C dtls: the peer's certificate matches a=fingerprint"));
}

TEST(dtls_a_wrong_fingerprint_stops_both_sides) {
  // The server was told (by "its SDP") to expect a different client: a man in the middle.
  TwoEnds t;
  auto other = dtls::Certificate::generate();
  Transport::Config sc = t.config(Role::Server);
  sc.remote_fingerprint = other->fingerprint();
  t.make(t.config(Role::Client), sc);
  t.run();
  CHECK(t.server->state() == State::Failed);
  CHECK(t.server->error().find("does not match the fingerprint") != std::string::npos);
  // The server tells the client why with a fatal alert, and the client stops too.
  CHECK(t.client->state() == State::Failed);
  CHECK(t.client->error().find("access_denied") != std::string::npos);

  // And the other way round: the client does not accept the server.
  TwoEnds u;
  Transport::Config cc = u.config(Role::Client);
  cc.remote_fingerprint[0] ^= 1;  // one bit
  u.make(cc, u.config(Role::Server));
  u.run();
  CHECK(u.client->state() == State::Failed);
  CHECK(u.client->error().find("does not match the fingerprint") != std::string::npos);
  CHECK(u.server->state() == State::Failed);
}

TEST(dtls_lost_flights_are_sent_again) {
  TwoEnds t;
  t.drop_from_client = [](int i) { return i == 0 || i == 2; };  // the first ClientHello, and one more
  t.drop_from_server = [](int i) { return i == 1; };            // the big server flight, once
  t.make(t.config(Role::Client), t.config(Role::Server));
  t.run(3000);
  CHECK(t.client->state() == State::Connected);
  CHECK(t.server->state() == State::Connected);
  CHECK(t.client->stats().timeouts + t.server->stats().timeouts >= 2);
  CHECK(t.logged("no answer within"));
}

TEST(dtls_nobody_answers_the_handshake_times_out) {
  TwoEnds t;
  t.server_answers = false;
  Transport::Config cc = t.config(Role::Client);
  cc.timeout_min_ms = 20;  // waits 20, 40, 80, 100 (capped) ms
  cc.timeout_max_ms = 100;
  t.make(cc, t.config(Role::Server));
  t.client->start();
  t.run_loop(1000);
  CHECK(t.client->state() == State::Failed);
  CHECK(t.client->error().find("timed out") != std::string::npos);
  CHECK_EQ(t.client->stats().timeouts, 4);  // after 20, 40, 80 ms: send again; after 100: over the maximum
  CHECK_EQ(int(t.from_client.size()), 4);  // the ClientHello, sent 4 times
}

TEST(dtls_server_without_cookies_answers_at_once) {
  TwoEnds t;
  Transport::Config sc = t.config(Role::Server);
  sc.cookies = false;
  t.make(t.config(Role::Client), sc);
  t.run();
  CHECK(t.client->state() == State::Connected);
  CHECK(t.server->state() == State::Connected);
  CHECK_EQ(t.server->stats().hello_verify_requests, 0);
  CHECK(!t.logged("HelloVerifyRequest"));
}

TEST(dtls_datagrams_before_start_wait_for_it) {
  // Like Chrome: its ClientHello arrives before our side has an ICE pair.
  TwoEnds t;
  t.make(t.config(Role::Client), t.config(Role::Server));
  t.client->start();
  t.loop.add_timer(120, [&] { t.server->start("127.0.0.1:5000"); });  // our pair is selected later
  t.run_loop(2000);
  CHECK(t.client->state() == State::Connected);
  CHECK(t.server->state() == State::Connected);
  CHECK(t.logged("datagram(s) arrived early, reading them now"));

  // The buffer is bounded: an endless stream of early packets is not kept.
  EventLoop loop;
  Transport::Config c = t.config(Role::Server);
  Transport idle(loop, c);
  // (pieces of a ClientHello: record header + handshake header + 12 bytes)
  Bytes hello_part = from_hex("16feff00000000000000000018" "01000585" "0000" "000000" "00000c" "000000000000000000000000");
  for (int i = 0; i < 20; i++) idle.receive(hello_part.data(), hello_part.size());
  CHECK_EQ(idle.stats().dropped_before_start, int(20 - Transport::kMaxEarlyDatagrams));
}

TEST(dtls_a_stray_client_hello_after_the_handshake_is_ignored) {
  TwoEnds t;
  t.make(t.config(Role::Client), t.config(Role::Server));
  t.run();
  CHECK(t.server->state() == State::Connected);
  if (t.from_client.empty()) return;
  // A late copy of the very first ClientHello (Chrome retransmits every 50 ms).
  Bytes hello = t.from_client[0];
  t.server->receive(hello.data(), hello.size());
  CHECK(t.server->state() == State::Connected);
  CHECK_EQ(t.server->stats().dropped_after_handshake, 1);
}

TEST(dtls_close_notify_ends_the_other_side) {
  TwoEnds t;
  t.make(t.config(Role::Client), t.config(Role::Server));
  t.run();
  CHECK(t.client->state() == State::Connected);
  t.client->close();
  CHECK(t.client->state() == State::Closed);
  t.run_loop(200);
  CHECK(t.server->state() == State::Closed);
  CHECK(t.logged("S dtls: the peer closed the connection"));
}

TEST(dtls_damaged_records_are_dropped_without_breaking_the_handshake) {
  // RFC 6347 §4.1.2.7: a datagram protocol drops records it cannot use
  // instead of failing the connection — UDP delivers damaged and stray
  // packets. Two such datagrams from the peer's address:
  //   a record of an epoch that does not exist yet (epoch 3)
  Bytes future = from_hex("16fefd00030000000000050010deadbeefdeadbeefdeadbeefdeadbeef");
  //   a record whose length runs past the end of the datagram
  Bytes cut = from_hex("16fefd00000000000000060100deadbeef");
  TwoEnds t;
  t.make(t.config(Role::Client), t.config(Role::Server));
  // 1. Before the first ClientHello (our gate drops them), to both ends.
  t.loop.add_timer(0, [&] {
    t.server->receive(future.data(), future.size());
    t.server->receive(cut.data(), cut.size());
    t.client->receive(future.data(), future.size());
    t.client->receive(cut.data(), cut.size());
  });
  // 2. In the middle: right after the server sent its big flight (Mbed TLS
  //    drops them at the record layer).
  t.drop_from_server = [&](int i) {
    if (i == 1)
      t.loop.add_timer(0, [&] {
        t.server->receive(future.data(), future.size());
        t.server->receive(cut.data(), cut.size());
      });
    return false;
  };
  t.run();
  CHECK(t.client->state() == State::Connected);
  CHECK(t.server->state() == State::Connected);
  CHECK_EQ(t.server->stats().dropped_before_hello, 2);

  // The gate also covers datagrams kept from before start().
  TwoEnds u;
  u.make(u.config(Role::Client), u.config(Role::Server));
  u.server->receive(future.data(), future.size());  // early, and not a ClientHello
  u.client->start();
  u.loop.add_timer(50, [&] { u.server->start("127.0.0.1:5000"); });
  u.run_loop(2000);
  CHECK(u.server->state() == State::Connected);
  CHECK_EQ(u.server->stats().dropped_before_hello, 1);
  // (A record that IS readable but holds a malformed handshake message is a
  // different matter: Mbed TLS ends the handshake with a decode_error alert.
  // Only the ICE-proven peer can get a packet this far.)
}

TEST(dtls_a_handshake_without_srtp_keys_is_refused) {
  // The client does not offer use_srtp: the handshake itself works, but it
  // yields no keys for media, so neither side may report "connected".
  TwoEnds t;
  Transport::Config cc = t.config(Role::Client);
  cc.offer_srtp = false;
  t.make(cc, t.config(Role::Server));
  t.run();
  CHECK(t.server->state() == State::Failed);
  CHECK(t.server->error().find("without an agreed SRTP profile") != std::string::npos);
  CHECK(t.client->state() == State::Failed);

  // With require_srtp off (a data-only session one day) the same handshake is fine.
  TwoEnds u;
  Transport::Config cc2 = u.config(Role::Client), sc2 = u.config(Role::Server);
  cc2.offer_srtp = false;
  cc2.require_srtp = sc2.require_srtp = false;
  u.make(cc2, sc2);
  u.run();
  CHECK(u.client->state() == State::Connected);
  CHECK(u.server->state() == State::Connected);
  CHECK_EQ(int(u.server->result().srtp_profile), 0);
}

TEST(dtls_describe_datagram_names_each_record) {
  // ClientHello fragment: record (22, feff, epoch 0, seq 0, length 24) +
  // handshake header (type 1, total 1413, seq 0, offset 0, fragment 12)
  Bytes part = from_hex("16feff00000000000000000018" "01000585" "0000" "000000" "00000c" "000000000000000000000000");
  CHECK_EQ(dtls::describe_datagram(part.data(), part.size()), std::string("ClientHello (bytes 0..12 of 1413)"));
  // ChangeCipherSpec + an encrypted record of epoch 1 in one datagram
  Bytes two = from_hex("14fefd0000000000000003000101" "16fefd000100000000000000040a0b0c0d");
  CHECK_EQ(dtls::describe_datagram(two.data(), two.size()),
           std::string("ChangeCipherSpec + [encrypted handshake, epoch 1]"));
  // OpenSSL's NewSessionTicket (type 4), seen in the Step 21 check against OpenSSL
  Bytes ticket = from_hex("16fefd0000000000000005" "0010" "04000004" "0005" "000000" "000004" "00000000");
  CHECK_EQ(dtls::describe_datagram(ticket.data(), ticket.size()), std::string("NewSessionTicket"));
  Bytes alert = from_hex("15fefd00000000000000000002022a");
  CHECK_EQ(dtls::describe_datagram(alert.data(), alert.size()), std::string("fatal alert bad_certificate"));
  Bytes junk = from_hex("16fe");
  CHECK_EQ(dtls::describe_datagram(junk.data(), junk.size()), std::string("not DTLS records"));
}

// ---- through PeerConnection: roles from a=setup, fingerprints from the SDP ---------------------

// ---- Step 21: the SRTP keys out of the handshake ----------------------------------------

// What both ends of one handshake must agree on: the same four values, and
// each end's "send" half is the other's "receive" half.
static void check_same_srtp_keys(const Transport& client, const Transport& server) {
  const dtls::SrtpKeys& c = client.srtp_keys();
  const dtls::SrtpKeys& s = server.srtp_keys();
  CHECK(!c.empty() && !s.empty());
  CHECK_EQ(int(c.profile), 1);
  CHECK_EQ(c.client.key.size(), size_t(16));
  CHECK_EQ(c.client.salt.size(), size_t(14));
  CHECK(c.client.key == s.client.key);
  CHECK(c.server.key == s.server.key);
  CHECK(c.client.salt == s.client.salt);
  CHECK(c.server.salt == s.server.salt);
  CHECK(client.srtp_outgoing().key == server.srtp_incoming().key);
  CHECK(client.srtp_outgoing().salt == server.srtp_incoming().salt);
  CHECK(server.srtp_outgoing().key == client.srtp_incoming().key);
  CHECK(client.srtp_outgoing().key != client.srtp_incoming().key);  // one key per direction
  CHECK(c.client.key != Bytes(16, 0));
  CHECK_EQ(client.result().srtp_keys_check, server.result().srtp_keys_check);
  CHECK_EQ(client.result().srtp_keys_check, c.check_value());
}

TEST(dtls_both_ends_make_the_same_srtp_keys) {
  TwoEnds t;
  t.make(t.config(Role::Client), t.config(Role::Server));
  t.run();
  CHECK(t.client->state() == State::Connected && t.server->state() == State::Connected);
  check_same_srtp_keys(*t.client, *t.server);
  // Used once, then wiped: only the 60 bytes stay.
  CHECK(t.logged("C dtls: master secret made") && t.logged("S dtls: master secret made"));
  CHECK(!t.client->holds_master_secret() && !t.server->holds_master_secret());
  CHECK(t.logged("C dtls: SRTP keys made: PRF(master secret, \"EXTRACTOR-dtls_srtp\", client_random + server_random) = "
                 "60 bytes = 2 x 16 key + 2 x 14 salt; we send with the client half; check value " +
                 t.client->result().srtp_keys_check));
  CHECK(t.logged("S dtls: SRTP keys made"));
}

TEST(dtls_srtp_keys_match_also_without_cookies_and_after_lost_flights) {
  // Without a cookie round the server never resets its context; with lost
  // flights both ends send again. Neither may change which secret is exported.
  TwoEnds t;
  Transport::Config sc = t.config(Role::Server);
  sc.cookies = false;
  t.make(t.config(Role::Client), sc);
  t.run();
  check_same_srtp_keys(*t.client, *t.server);

  // Lose the server's big flight (flight 4) once, and the client's flight 5
  // (Certificate ... Finished) once. Picked by content, not by number: which
  // copies are sent depends on the timers. The handshake type of a datagram's
  // first record is at byte 13 (13-byte record header, then the handshake header).
  TwoEnds u;
  bool lost_server_flight = false, lost_client_flight = false;
  u.drop_from_server = [&](int n) {
    const Bytes& d = u.from_server[size_t(n)];
    if (lost_server_flight || d.size() < 14 || d[0] != 22 || d[13] != 2) return false;  // 2 = ServerHello
    return lost_server_flight = true;
  };
  u.drop_from_client = [&](int n) {
    const Bytes& d = u.from_client[size_t(n)];
    if (lost_client_flight || d.size() < 14 || d[0] != 22 || d[13] != 11) return false;  // 11 = Certificate
    return lost_client_flight = true;
  };
  u.make(u.config(Role::Client), u.config(Role::Server));
  u.run(3000);
  CHECK(lost_server_flight && lost_client_flight);
  CHECK(u.client->stats().timeouts >= 1 && u.server->stats().timeouts >= 1);  // both had to send again
  CHECK(u.client->state() == State::Connected && u.server->state() == State::Connected);
  check_same_srtp_keys(*u.client, *u.server);
}

TEST(dtls_every_handshake_makes_new_srtp_keys) {
  // Same two certificates, two handshakes: fresh randoms and fresh ECDHE
  // shares each time, so nothing carries over from one call to the next.
  TwoEnds t, u;
  u.client_cert = t.client_cert;
  u.server_cert = t.server_cert;
  t.make(t.config(Role::Client), t.config(Role::Server));
  u.make(u.config(Role::Client), u.config(Role::Server));
  t.run();
  u.run();
  check_same_srtp_keys(*t.client, *t.server);
  check_same_srtp_keys(*u.client, *u.server);
  CHECK(t.client->srtp_keys().client.key != u.client->srtp_keys().client.key);
  CHECK(t.client->result().srtp_keys_check != u.client->result().srtp_keys_check);
}

TEST(dtls_no_srtp_keys_without_a_finished_handshake) {
  // A failed handshake leaves no keys and no master secret. The server does
  // not accept the client's certificate: by then the client has sent flight 5
  // and has made the master secret; the server's access_denied ends it.
  TwoEnds t;
  Transport::Config sc = t.config(Role::Server);
  sc.remote_fingerprint[0] ^= 1;
  t.make(t.config(Role::Client), sc);
  t.run();
  CHECK(t.client->state() == State::Failed && t.server->state() == State::Failed);
  CHECK(t.logged("C dtls: master secret made"));  // the client had it ...
  CHECK(!t.client->holds_master_secret());        // ... and the failure wiped it
  CHECK(!t.server->holds_master_secret());
  CHECK(t.client->srtp_keys().empty() && t.server->srtp_keys().empty());
  CHECK_EQ(t.client->result().srtp_keys_check, std::string(""));

  // No SRTP profile agreed (allowed here): connected, but no keys.
  TwoEnds u;
  Transport::Config cc2 = u.config(Role::Client), sc2 = u.config(Role::Server);
  cc2.offer_srtp = false;
  cc2.require_srtp = sc2.require_srtp = false;
  u.make(cc2, sc2);
  u.run();
  CHECK(u.server->state() == State::Connected);
  CHECK(u.client->srtp_keys().empty() && u.server->srtp_keys().empty());
}

namespace {

struct Call {
  EventLoop loop;
  std::unique_ptr<pc::PeerConnection> camera, viewer;
  std::vector<std::string> log;
  std::function<std::string(std::string)> tamper = [](std::string sdp) { return sdp; };  // the path between them

  static pc::Configuration config(bool is_camera) {
    pc::Configuration c;
    c.media.push_back(pc::camera_video_capability());
    c.ice.loopback_only = true;
    if (!is_camera) {
      c.media[0].can_send = false;
      c.media[0].can_recv = true;
      c.media[0].rids.clear();
    }
    return c;
  }
  Call() {
    camera = std::make_unique<pc::PeerConnection>(loop, config(true));
    viewer = std::make_unique<pc::PeerConnection>(loop, config(false));
    camera->on_log = [this](const std::string& s) { log.push_back("camera " + s); };
    viewer->on_log = [this](const std::string& s) { log.push_back("viewer " + s); };
    camera->on_ice_candidate = [this](const pc::IceCandidate& c) { viewer->add_ice_candidate(c); };
    viewer->on_ice_candidate = [this](const pc::IceCandidate& c) { camera->add_ice_candidate(c); };
  }
  // offerer -> answerer, the way a page and a camera would do it.
  void negotiate(pc::PeerConnection& offerer, pc::PeerConnection& answerer) {
    auto offer = offerer.create_offer();
    CHECK(offer && offerer.set_local_description(*offer));
    if (!offer) return;
    CHECK(answerer.set_remote_description({pc::SdpType::Offer, tamper(offer->sdp)}));
    auto answer = answerer.create_answer();
    CHECK(answer && answerer.set_local_description(*answer));
    if (!answer) return;
    CHECK(offerer.set_remote_description({pc::SdpType::Answer, tamper(answer->sdp)}));
  }
  void run(int ms = 3000) {
    std::function<void()> check = [&] {
      auto settled = [](const pc::PeerConnection& p) {
        return p.connection_state() == pc::ConnectionState::Connected || p.connection_state() == pc::ConnectionState::Failed;
      };
      if (settled(*camera) && settled(*viewer)) return loop.stop();
      loop.add_timer(5, check);
    };
    loop.add_timer(5, check);
    loop.add_timer(ms, [&] { loop.stop(); });
    loop.run();
  }
  bool logged(const std::string& part) const {
    for (const std::string& l : log)
      if (l.find(part) != std::string::npos) return true;
    return false;
  }
};

}  // namespace

TEST(pc_dtls_viewer_offers_camera_answers_active_and_is_the_client) {
  Call c;
  c.negotiate(*c.viewer, *c.camera);
  c.run();
  CHECK(c.camera->connection_state() == pc::ConnectionState::Connected);
  CHECK(c.viewer->connection_state() == pc::ConnectionState::Connected);
  CHECK(c.camera->dtls() && c.camera->dtls()->role() == Role::Client);  // our answer said a=setup:active
  CHECK(c.viewer->dtls() && c.viewer->dtls()->role() == Role::Server);
  if (c.camera->dtls()) CHECK_EQ(int(c.camera->dtls()->result().srtp_profile), 1);
  // Step 21: the camera (DTLS client) sends with the client half; the viewer decrypts with it.
  if (c.camera->dtls() && c.viewer->dtls()) {
    check_same_srtp_keys(*c.camera->dtls(), *c.viewer->dtls());
    CHECK(c.camera->dtls()->srtp_outgoing().key == c.viewer->dtls()->srtp_keys().client.key);
  }
}

TEST(pc_dtls_camera_offers_viewer_answers_active_camera_is_the_server) {
  Call c;
  c.negotiate(*c.camera, *c.viewer);
  c.run();
  CHECK(c.camera->connection_state() == pc::ConnectionState::Connected);
  CHECK(c.viewer->connection_state() == pc::ConnectionState::Connected);
  CHECK(c.camera->dtls() && c.camera->dtls()->role() == Role::Server);
  CHECK(c.viewer->dtls() && c.viewer->dtls()->role() == Role::Client);
  if (c.camera->dtls()) CHECK_EQ(c.camera->dtls()->stats().hello_verify_requests, 1);
  // Step 21: now the camera is the DTLS server and sends with the server half.
  if (c.camera->dtls() && c.viewer->dtls()) {
    check_same_srtp_keys(*c.viewer->dtls(), *c.camera->dtls());
    CHECK(c.camera->dtls()->srtp_outgoing().key == c.viewer->dtls()->srtp_keys().server.key);
  }
}

TEST(pc_dtls_a_changed_fingerprint_on_the_way_fails_the_call) {
  // Someone on the signaling path swaps the fingerprint in the viewer's offer
  // for their own: the camera must refuse the certificate it is then shown.
  Call c;
  auto intruder = dtls::Certificate::generate();
  std::string real = c.viewer->certificate()->fingerprint_text();
  c.tamper = [&](std::string sdp) {
    size_t at = sdp.find(real);
    if (at != std::string::npos) sdp.replace(at, real.size(), intruder->fingerprint_text());
    return sdp;
  };
  c.negotiate(*c.viewer, *c.camera);
  c.run();
  CHECK(c.camera->connection_state() == pc::ConnectionState::Failed);
  CHECK(c.viewer->connection_state() == pc::ConnectionState::Failed);
  CHECK(c.logged("camera dtls: the peer's certificate does not match the fingerprint in its SDP"));
}

TEST(pc_dtls_close_sends_close_notify) {
  Call c;
  c.negotiate(*c.viewer, *c.camera);
  c.run();
  CHECK(c.viewer->connection_state() == pc::ConnectionState::Connected);
  c.camera->close();  // the camera hangs up
  c.loop.add_timer(200, [&] { c.loop.stop(); });
  c.loop.run();
  CHECK(c.viewer->connection_state() == pc::ConnectionState::Closed);
  CHECK(c.logged("viewer dtls: the peer closed the connection"));
}

TEST(pc_without_a_sha256_fingerprint_stays_failed) {
  // The viewer's SDP names only a hash we cannot check. "failed" must stay
  // "failed" when ICE connects later, and close() then reports "closed".
  Call c;
  std::string real = "a=fingerprint:sha-256 " + c.viewer->certificate()->fingerprint_text();
  c.tamper = [&](std::string sdp) {
    size_t at = sdp.find(real);
    if (at != std::string::npos)  // a 48-byte sha-384 value (not a real hash: it is never checked)
      sdp.replace(at, real.size(), "a=fingerprint:sha-384 " + c.viewer->certificate()->fingerprint_text() + ":" +
                                       c.viewer->certificate()->fingerprint_text().substr(0, 47));
    return sdp;
  };
  std::vector<pc::ConnectionState> seen;
  c.camera->on_connection_state = [&](pc::ConnectionState s) { seen.push_back(s); };
  c.negotiate(*c.viewer, *c.camera);
  c.loop.add_timer(600, [&] { c.loop.stop(); });  // long enough for ICE to connect
  c.loop.run();
  CHECK(c.camera->ice_agent() && c.camera->ice_agent()->state() == ice::State::Connected);
  CHECK(c.camera->connection_state() == pc::ConnectionState::Failed);
  CHECK(c.logged("camera dtls: the remote description has no sha-256 fingerprint"));
  for (pc::ConnectionState s : seen) CHECK(s == pc::ConnectionState::Failed);  // never back to "connecting"
  c.camera->close();
  CHECK(c.camera->connection_state() == pc::ConnectionState::Closed);
}

TEST(pc_close_before_any_dtls_reports_closed) {
  Call c;
  auto offer = c.camera->create_offer();
  CHECK(offer && c.camera->set_local_description(*offer));  // no answer yet: no DTLS transport
  c.camera->close();
  CHECK(c.camera->connection_state() == pc::ConnectionState::Closed);
}

// ---- Step 22: media through the connected call ---------------------------------------------------

namespace {

// Plain RTP: header (SSRC, SEQ) + a payload with a recognisable pattern.
Bytes media_packet(uint16_t seq, uint32_t ssrc, size_t payload) {
  Bytes p = {0x80, 96, uint8_t(seq >> 8), uint8_t(seq), 0, 0, 0, 0,
             uint8_t(ssrc >> 24), uint8_t(ssrc >> 16), uint8_t(ssrc >> 8), uint8_t(ssrc)};
  for (size_t i = 0; i < payload; i++) p.push_back(uint8_t(seq + i));
  return p;
}

void media_flows_both_ways(Call& c) {
  CHECK(c.camera->connection_state() == pc::ConnectionState::Connected);
  CHECK(c.viewer->connection_state() == pc::ConnectionState::Connected);
  CHECK(c.logged("camera srtp: session keys made"));
  CHECK(c.logged("viewer srtp: session keys made"));

  std::vector<Bytes> video, reports;
  c.viewer->on_rtp = [&](const uint8_t* d, size_t n) { video.emplace_back(d, d + n); };
  c.camera->on_rtcp = [&](const uint8_t* d, size_t n) { reports.emplace_back(d, d + n); };
  // Camera -> viewer: 50 video packets. Viewer -> camera: 3 receiver reports.
  // PACED, one every 2 ms, as a real sender does (Step 32): lwIP on the ESP32
  // queues only 6 datagrams per UDP socket (CONFIG_LWIP_UDP_RECVMBOX_SIZE), so
  // 50 sent before the loop runs once arrive as 6 there.
  for (uint16_t i = 0; i < 50; i++) {
    c.loop.add_timer(2 * i, [&c, i] {
      Bytes p = media_packet(uint16_t(20000 + i), 0xc0ffee, 1100);
      CHECK(c.camera->send_rtp(p.data(), p.size()));
    });
  }
  const Bytes rr = {0x80, 201, 0, 1, 0, 0, 0, 1};
  for (int i = 0; i < 3; i++) CHECK(c.viewer->send_rtcp(rr.data(), rr.size()));
  c.loop.add_timer(400, [&] { c.loop.stop(); });
  c.loop.run();

  CHECK_EQ(video.size(), size_t(50));
  for (size_t i = 0; i < video.size(); i++) CHECK(video[i] == media_packet(uint16_t(20000 + i), 0xc0ffee, 1100));
  CHECK_EQ(reports.size(), size_t(3));
  for (const Bytes& r : reports) CHECK(r == rr);
  CHECK_EQ(int(c.camera->srtp_stats().rtp_out), 50);
  CHECK_EQ(int(c.viewer->srtp_stats().rtp_in), 50);
  CHECK_EQ(int(c.viewer->srtp_stats().rtcp_out), 3);
  CHECK_EQ(int(c.camera->srtp_stats().rtcp_in), 3);
  CHECK_EQ(int(c.camera->srtp_stats().rejected + c.viewer->srtp_stats().rejected), 0);
  CHECK(c.logged("viewer srtp: first RTP packet authenticated and decrypted: SSRC 0x00c0ffee, index 20000, 1122 -> 1112 bytes"));
  // An empty RR is all header: nothing after byte 8 to decrypt, and the log says so.
  CHECK(c.logged("camera srtcp: packet 1 authenticated (nothing to decrypt: all 8 bytes are header) (22 -> 8 bytes, index 0): RR from 0x00000001 (0 reports)"));
}

}  // namespace

TEST(pc_srtp_media_flows_when_the_camera_is_the_dtls_client) {
  Call c;
  c.negotiate(*c.viewer, *c.camera);
  c.run();
  CHECK(c.camera->dtls() && c.camera->dtls()->role() == Role::Client);
  media_flows_both_ways(c);
  CHECK(c.logged("camera srtp: session keys made (RFC 3711 §4.3): we send with the client master key"));
}

TEST(pc_srtp_media_flows_when_the_camera_is_the_dtls_server) {
  Call c;
  c.negotiate(*c.camera, *c.viewer);
  c.run();
  CHECK(c.camera->dtls() && c.camera->dtls()->role() == Role::Server);
  media_flows_both_ways(c);
  CHECK(c.logged("camera srtp: session keys made (RFC 3711 §4.3): we send with the server master key"));
}

TEST(pc_srtp_nothing_is_sent_before_dtls_or_after_close) {
  // The refusals must come from the missing KEYS: so ICE must be there each time.
  Call c;
  const Bytes p = media_packet(1, 7, 100);
  c.negotiate(*c.viewer, *c.camera);
  CHECK(c.camera->ice_agent() != nullptr);         // ICE exists ...
  CHECK(!c.camera->send_rtp(p.data(), p.size()));  // ... but DTLS has not run: no keys
  c.run();
  CHECK(c.camera->send_rtp(p.data(), p.size()));
  // The camera hangs up: its close_notify closes the viewer's DTLS while the
  // viewer's ICE stays up. The viewer's keys must be gone with the DTLS session.
  c.camera->close();
  c.loop.add_timer(200, [&] { c.loop.stop(); });
  c.loop.run();
  CHECK(c.viewer->dtls() && c.viewer->dtls()->state() == dtls::State::Closed);
  CHECK(c.viewer->ice_agent() != nullptr);
  CHECK(!c.viewer->send_rtp(p.data(), p.size()));
  CHECK(!c.viewer->send_rtcp(p.data(), p.size()));
}

TEST(pc_srtp_the_camera_never_sends_one_seq_twice) {
  // Our sender refuses any SEQ it has used (srtp/replay.h: with a different
  // payload it would reuse a keystream; it cannot tell an identical resend
  // apart). The PeerConnection reports the refusal. (The viewer's replay
  // window, for copies an attacker sends, is tested in test_srtp.cpp.)
  Call c;
  c.negotiate(*c.viewer, *c.camera);
  c.run();
  int got = 0;
  c.viewer->on_rtp = [&](const uint8_t*, size_t) { got++; };
  const Bytes p = media_packet(500, 9, 200);
  CHECK(c.camera->send_rtp(p.data(), p.size()));
  CHECK(!c.camera->send_rtp(p.data(), p.size()));  // the sender refuses the same SEQ
  c.loop.add_timer(200, [&] { c.loop.stop(); });
  c.loop.run();
  CHECK_EQ(got, 1);
  CHECK(c.logged("camera srtp: not sent: replayed"));
}

TEST(pc_srtp_answering_from_inside_the_receive_callback) {
  // Steps 31-33 answer a report at once (a NACK, a PLI): send_rtcp from inside
  // on_rtcp, while the received packet is still being read.
  Call c;
  c.negotiate(*c.viewer, *c.camera);
  c.run();
  const Bytes rr = {0x80, 201, 0, 1, 0, 0, 0, 1};
  const Bytes pli = {0x81, 206, 0, 2, 0, 0, 0, 2, 0, 0, 0, 3};  // PLI from SSRC 2 about SSRC 3
  std::vector<Bytes> at_camera, at_viewer;
  c.camera->on_rtcp = [&](const uint8_t* d, size_t n) {
    Bytes before(d, d + n);
    // A big answer, so the send buffer would have to grow.
    Bytes answer = pli;
    answer.resize(1200, 0);
    answer[2] = uint8_t((1200 / 4 - 1) >> 8), answer[3] = uint8_t(1200 / 4 - 1);
    CHECK(c.camera->send_rtcp(answer.data(), answer.size()));
    CHECK(Bytes(d, d + n) == before);  // the received packet is untouched by the send
    at_camera.push_back(before);
  };
  c.viewer->on_rtcp = [&](const uint8_t* d, size_t n) { at_viewer.emplace_back(d, d + n); };
  CHECK(c.viewer->send_rtcp(rr.data(), rr.size()));
  c.loop.add_timer(300, [&] { c.loop.stop(); });
  c.loop.run();
  CHECK_EQ(at_camera.size(), size_t(1));
  if (!at_camera.empty()) CHECK(at_camera[0] == rr);
  CHECK_EQ(at_viewer.size(), size_t(1));
  if (!at_viewer.empty()) CHECK_EQ(at_viewer[0].size(), size_t(1200));
  CHECK(c.logged("viewer srtcp: packet 1 authenticated and decrypted (1214 -> 1200 bytes, index 0): PLI from 0x00000002"));
}
