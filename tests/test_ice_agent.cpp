// ICE connectivity-check tests (Step 16): two of OUR agents in one process, on
// 127.0.0.1, wired together the way signaling would wire them.

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "core/socket.h"
#include "ice/agent.h"
#include "stun/message.h"
#include "test.h"

using namespace wr;
using ice::Agent;
using ice::CandidateType;
using ice::PacketKind;
using ice::PairState;
using ice::Role;
using ice::SendResult;
using ice::State;

// ---- STUN attributes added for ICE ----------------------------------------------------

TEST(stun_ice_attributes_roundtrip) {
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  m.attrs.push_back(stun::make_u32(stun::kAttrPriority, 1862270975u));
  m.attrs.push_back(stun::make_u64(stun::kAttrIceControlling, 0x0123456789abcdefull));
  Bytes wire = stun::serialize(m);
  // PRIORITY 0x0024, length 4, value big-endian — right after the 20-byte header.
  CHECK_EQ(to_hex(wire.data() + 20, 8), std::string("002400046effffff"));
  auto back = stun::parse(wire.data(), wire.size());
  CHECK(back.has_value());
  CHECK_EQ(stun::decode_u32(*back->find(stun::kAttrPriority)).value_or(0), 1862270975u);
  CHECK(stun::decode_u64(*back->find(stun::kAttrIceControlling)).value_or(0) == 0x0123456789abcdefull);
  CHECK(!stun::decode_u64(*back->find(stun::kAttrPriority)).has_value());  // wrong length
}

// ---- pair priority: RFC 8445 §6.1.2.3 -----------------------------------------------------

TEST(ice_pair_priority_formula) {
  uint32_t host = ice::priority(CandidateType::Host, 65535);    // 2130706431
  uint32_t srflx = ice::priority(CandidateType::Srflx, 65535);  // 1694498815
  // 2^32 * MIN + 2 * MAX + (G > D)
  CHECK(ice::pair_priority(host, srflx) == (uint64_t(srflx) << 32) + 2 * uint64_t(host) + 1);
  CHECK(ice::pair_priority(srflx, host) == (uint64_t(srflx) << 32) + 2 * uint64_t(host));
  // Both agents get the same number: G and D are roles, not "mine" and "yours".
  // host<->host beats host<->srflx: a pair is as good as its worse end.
  CHECK(ice::pair_priority(host, host) > ice::pair_priority(host, srflx));
}

// ---- two agents -----------------------------------------------------------------------------

struct TwoAgents {
  EventLoop loop;
  ice::Credentials cred_a = ice::random_credentials(), cred_b = ice::random_credentials();
  std::unique_ptr<Agent> a, b;
  std::vector<std::string> log;
  int64_t consent_interval_ms = 5000, consent_timeout_ms = 30000;  // RFC values unless a test shortens them
  std::function<void()> after_ms_300;  // something to do in the middle of the run
  std::function<void()> on_created;    // right after the agents exist, before they start

  // tell_b: does B learn A's candidates through "signaling"? (false = like Chrome's
  // mDNS candidate, which we cannot use.)   b_knows_pwd: B has A's real password?
  void run(Role role_a, Role role_b, bool tell_b = true, bool b_knows_pwd = true, int ms = 600) {
    Agent::Config ca, cb;
    ca.local = cred_a;
    ca.role = role_a;
    ca.gather.loopback_only = true;
    cb.local = cred_b;
    cb.role = role_b;
    cb.gather.loopback_only = true;
    ca.consent_interval_ms = cb.consent_interval_ms = consent_interval_ms;
    ca.consent_timeout_ms = cb.consent_timeout_ms = consent_timeout_ms;
    a = std::make_unique<Agent>(loop, ca);
    b = std::make_unique<Agent>(loop, cb);
    a->on_log = [&](const std::string& s) { log.push_back("A " + s); };
    b->on_log = [&](const std::string& s) { log.push_back("B " + s); };
    a->on_candidate = [&, tell_b](const ice::Candidate& c) {
      if (tell_b) b->add_remote_candidate(c);
    };
    b->on_candidate = [&](const ice::Candidate& c) { a->add_remote_candidate(c); };
    if (on_created) on_created();
    a->start();
    b->start();
    a->set_remote_credentials(cred_b.ufrag, cred_b.pwd);
    b->set_remote_credentials(cred_a.ufrag, b_knows_pwd ? cred_a.pwd : std::string("wrongwrongwrongwrongwrong"));
    if (after_ms_300) loop.add_timer(300, [&] { after_ms_300(); });
    loop.add_timer(ms, [&] { loop.stop(); });
    loop.run();
  }
  bool logged(const std::string& part) const {
    for (const std::string& l : log)
      if (l.find(part) != std::string::npos) return true;
    return false;
  }
};

TEST(ice_checks_succeed_in_both_directions) {
  TwoAgents t;
  t.run(Role::Controlling, Role::Controlled);
  CHECK_EQ(t.a->succeeded_pairs(), size_t(1));
  CHECK_EQ(t.b->succeeded_pairs(), size_t(1));
  CHECK(t.a->pairs()[0].requests_received >= 1);  // B's check reached A and was answered
  CHECK(t.b->pairs()[0].requests_received >= 1);
  CHECK(t.a->role() == Role::Controlling);
  CHECK(t.b->role() == Role::Controlled);
  // Same pair, same priority on both sides.
  CHECK(t.a->pairs()[0].priority == t.b->pairs()[0].priority);
  CHECK(!t.logged("role conflict"));
}

TEST(ice_unknown_sender_becomes_peer_reflexive_and_gets_a_triggered_check) {
  TwoAgents t;
  t.run(Role::Controlling, Role::Controlled, /*tell_b=*/false);
  // B was never told A's address. It learned it from A's first check ...
  CHECK_EQ(t.b->remote_candidates().size(), size_t(1));
  CHECK(t.b->remote_candidates()[0].candidate.type == CandidateType::Prflx);
  // ... with the priority A put in its PRIORITY attribute ...
  CHECK_EQ(t.b->remote_candidates()[0].candidate.priority, ice::priority(CandidateType::Prflx, 65535));
  // ... and checked it straight back.
  CHECK_EQ(t.b->succeeded_pairs(), size_t(1));
  CHECK_EQ(t.a->succeeded_pairs(), size_t(1));
  CHECK(t.logged("new peer-reflexive candidate"));
}

TEST(ice_role_conflict_is_resolved_by_the_tie_breaker) {
  for (Role both : {Role::Controlling, Role::Controlled}) {
    TwoAgents t;
    t.run(both, both);
    CHECK(t.a->role() != t.b->role());  // exactly one of each now
    CHECK_EQ(t.a->succeeded_pairs(), size_t(1));
    CHECK_EQ(t.b->succeeded_pairs(), size_t(1));
    CHECK(t.logged("role conflict"));
  }
}

TEST(ice_wrong_password_never_succeeds) {
  TwoAgents t;
  t.run(Role::Controlling, Role::Controlled, true, /*b_knows_pwd=*/false);
  // B signs with a wrong key: A rejects every request with 401 and learns nothing from them.
  CHECK(t.logged("REJECTED with 401"));
  CHECK_EQ(t.b->succeeded_pairs(), size_t(0));
  CHECK_EQ(t.a->pairs()[0].requests_received, 0);
  // The other direction works: A signs with B's password (which it has), B
  // answers, A accepts the answer. One direction only = not a usable pair for B.
  CHECK_EQ(t.a->succeeded_pairs(), size_t(1));
}

TEST(ice_stranger_without_credentials_gets_an_error_and_no_pair) {
  EventLoop loop;
  Agent::Config cfg;
  cfg.local = ice::random_credentials();
  cfg.gather.loopback_only = true;
  Agent agent(loop, cfg);
  agent.start();
  SocketAddr target = agent.gatherer().bases()[0]->local;

  UdpSocket stranger;
  CHECK(stranger.bind(0, "127.0.0.1"));
  std::vector<int> codes;
  loop.watch_readable(stranger.fd(), [&] {
    uint8_t buf[1500];
    SocketAddr from;
    long n;
    while ((n = stranger.recv_from(buf, sizeof buf, from)) >= 0) {
      auto m = stun::parse(buf, size_t(n));
      if (!m || m->type != stun::kBindingError) continue;
      CHECK(stun::check_integrity(buf, size_t(n), Bytes{}) == stun::Integrity::Absent);  // errors to strangers are unsigned
      if (auto* e = m->find(stun::kAttrErrorCode)) codes.push_back(stun::decode_error_code(*e).value_or(0));
    }
  });
  // 1. a bare Binding Request (what a port scanner or a plain STUN client sends)
  Bytes bare = stun::build_binding_request(stun::random_txid());
  stranger.send_to(bare.data(), bare.size(), target);
  // 2. right USERNAME, but signed with a guessed password
  stun::Message m;
  m.type = stun::kBindingRequest;
  m.txid = stun::random_txid();
  m.attrs.push_back(stun::make_username(cfg.local.ufrag + ":evil"));
  Bytes guess{'g', 'u', 'e', 's', 's'};
  Bytes forged = stun::serialize(m, stun::Seal{&guess, true});
  stranger.send_to(forged.data(), forged.size(), target);
  // 3. garbage that is not STUN at all
  uint8_t junk[40] = {22, 254, 253};  // looks like DTLS
  stranger.send_to(junk, sizeof junk, target);

  loop.add_timer(200, [&] { loop.stop(); });
  loop.run();
  loop.unwatch(stranger.fd());
  CHECK_EQ(codes.size(), size_t(2));
  if (codes.size() == 2) {
    CHECK_EQ(codes[0], 400);
    CHECK_EQ(codes[1], 401);
  }
  CHECK_EQ(agent.remote_candidates().size(), size_t(0));  // nothing learned from a stranger
  CHECK_EQ(agent.pairs().size(), size_t(0));
  CHECK_EQ(agent.data_stats().dropped_unproven, 1u);      // Step 18: the DTLS look-alike went nowhere
}

TEST(ice_remote_candidate_filter) {
  EventLoop loop;
  Agent::Config cfg;
  cfg.local = ice::random_credentials();
  cfg.gather.loopback_only = true;
  Agent agent(loop, cfg);
  agent.start();
  std::string why;
  auto cand = [](const char* line) { return *ice::parse_candidate(line); };
  // Chrome's mDNS host candidate: accepted, and resolved on the side (Step 39,
  // ice/mdns.h). No remote candidate until an answer gives its address.
  CHECK(agent.add_remote_candidate(cand("candidate:1 1 udp 2113937151 ef3961f2-a1c9.local 59993 typ host"), &why));
  CHECK_EQ(agent.remote_candidates().size(), size_t(0));
  // Any other name: no DNS here.
  CHECK(!agent.add_remote_candidate(cand("candidate:1 1 udp 2113937151 camera.example.com 59993 typ host"), &why));
  CHECK_EQ(why, std::string("not an IPv4 address (IPv6?)"));
  CHECK(!agent.add_remote_candidate(cand("candidate:1 1 tcp 1518280447 192.168.0.9 9 typ host tcptype active"), &why));
  CHECK(agent.add_remote_candidate(cand("candidate:1 1 udp 2130706431 127.0.0.1 40000 typ host")));
  CHECK(agent.add_remote_candidate(cand("candidate:1 1 udp 2130706431 127.0.0.1 40000 typ host")));  // duplicate: fine
  CHECK_EQ(agent.remote_candidates().size(), size_t(1));
  CHECK_EQ(agent.pairs().size(), size_t(1));
  // Untrusted input: the list is bounded.
  for (int i = 0; i < 40; i++) {
    ice::Candidate c = cand("candidate:1 1 udp 2130706431 127.0.0.1 40000 typ host");
    c.port = uint16_t(41000 + i);
    agent.add_remote_candidate(c);
  }
  CHECK_EQ(agent.remote_candidates().size(), Agent::kMaxRemoteCandidates);
}

// ---- Step 17: nomination ----------------------------------------------------------------------

TEST(ice_controlling_nominates_and_both_select_the_same_pair) {
  TwoAgents t;
  t.run(Role::Controlling, Role::Controlled);
  CHECK(t.a->state() == State::Connected);
  CHECK(t.b->state() == State::Connected);
  CHECK(t.a->selected() != nullptr && t.b->selected() != nullptr);
  if (!t.a->selected() || !t.b->selected()) return;
  CHECK(t.a->selected()->nominated && t.b->selected()->nominated);
  // The same path, seen from both ends: A's local socket is B's remote address.
  CHECK(t.a->gatherer().bases()[t.a->selected()->base]->local ==
        t.b->remote_candidates()[t.b->selected()->remote].addr);
  CHECK(t.logged("A NOMINATE"));   // only the controlling side sends USE-CANDIDATE
  CHECK(!t.logged("B NOMINATE"));
  CHECK(t.logged("B nominated by the peer"));
}

TEST(ice_nomination_survives_a_role_conflict) {
  TwoAgents t;
  t.run(Role::Controlling, Role::Controlling);
  CHECK(t.a->role() != t.b->role());
  CHECK(t.a->state() == State::Connected);
  CHECK(t.b->state() == State::Connected);
}

TEST(ice_no_pair_no_connection) {
  // A knows a remote candidate where nobody listens: checking, never connected.
  EventLoop loop;
  Agent::Config cfg;
  cfg.local = ice::random_credentials();
  cfg.role = Role::Controlling;
  cfg.gather.loopback_only = true;
  Agent agent(loop, cfg);
  CHECK(agent.state() == State::New);
  agent.start();
  agent.set_remote_credentials("abcd", "0123456789012345678901");
  agent.add_remote_candidate(*ice::parse_candidate("candidate:1 1 udp 2130706431 127.0.0.1 9 typ host"));
  loop.add_timer(300, [&] { loop.stop(); });
  loop.run();
  CHECK(agent.state() == State::Checking);
  CHECK(agent.selected() == nullptr);
}

// ---- Step 17: consent freshness (RFC 7675) ------------------------------------------------------

TEST(ice_consent_checks_keep_the_connection) {
  TwoAgents t;
  t.consent_interval_ms = 40;
  t.consent_timeout_ms = 200;
  t.run(Role::Controlling, Role::Controlled, true, true, /*ms=*/900);  // > 4 timeouts
  CHECK(t.a->state() == State::Connected);
  CHECK(t.b->state() == State::Connected);
  // Roughly one check per 40 ms for ~700 ms, each answered (loopback loses nothing).
  CHECK(t.a->consent_checks_sent() >= 8);
  CHECK(t.a->consent_checks_answered() >= t.a->consent_checks_sent() - 1);
  CHECK(t.b->consent_checks_answered() >= 8);
}

TEST(ice_consent_expires_when_the_peer_goes_away) {
  TwoAgents t;
  t.consent_interval_ms = 40;
  t.consent_timeout_ms = 200;
  bool was_connected = false;
  t.after_ms_300 = [&] {
    was_connected = t.a->state() == State::Connected;
    t.b.reset();  // the viewer vanishes without a word: sockets closed, no "bye"
  };
  t.run(Role::Controlling, Role::Controlled, true, true, 900);
  CHECK(was_connected);
  CHECK(t.a->state() == State::Failed);
  CHECK(t.logged("A consent EXPIRED"));
}

TEST(ice_requests_from_the_peer_do_not_renew_consent) {
  // RFC 7675: only a signed ANSWER proves the peer still wants our packets.
  // The peer here is a raw socket. Phase 1: it answers A's requests like a real
  // peer, so A connects. Phase 2: it keeps SENDING valid requests but answers
  // nothing. A must lose consent all the same.
  EventLoop loop;
  Agent::Config cfg;
  cfg.local = ice::random_credentials();
  cfg.role = Role::Controlling;
  cfg.gather.loopback_only = true;
  cfg.consent_interval_ms = 40;
  cfg.consent_timeout_ms = 200;
  Agent agent(loop, cfg);
  agent.start();
  ice::Credentials peer = ice::random_credentials();
  agent.set_remote_credentials(peer.ufrag, peer.pwd);
  SocketAddr target = agent.gatherer().bases()[0]->local;

  UdpSocket sock;
  CHECK(sock.bind(0, "127.0.0.1"));
  Bytes our_key(cfg.local.pwd.begin(), cfg.local.pwd.end()), peer_key(peer.pwd.begin(), peer.pwd.end());
  bool answering = true;  // phase 1: behave like a real peer, so that A connects
  loop.watch_readable(sock.fd(), [&] {
    uint8_t buf[1500];
    SocketAddr from;
    long n;
    while ((n = sock.recv_from(buf, sizeof buf, from)) >= 0) {
      auto m = stun::parse(buf, size_t(n));
      if (!answering || !m || m->type != stun::kBindingRequest) continue;
      stun::Message resp;
      resp.type = stun::kBindingSuccess;
      resp.txid = m->txid;
      resp.attrs.push_back(stun::make_xor_address(stun::Address{4, from.ip(), from.port()}, m->txid));
      Bytes out = stun::serialize(resp, stun::Seal{&peer_key, true});
      sock.send_to(out.data(), out.size(), from);
    }
  });
  int requests_sent = 0;
  std::function<void()> send_request = [&] {
    stun::Message m;
    m.type = stun::kBindingRequest;
    m.txid = stun::random_txid();
    m.attrs.push_back(stun::make_username(cfg.local.ufrag + ":" + peer.ufrag));
    m.attrs.push_back(stun::make_u32(stun::kAttrPriority, ice::priority(CandidateType::Prflx, 65535)));
    m.attrs.push_back(stun::make_u64(stun::kAttrIceControlled, 1));
    Bytes out = stun::serialize(m, stun::Seal{&our_key, true});
    sock.send_to(out.data(), out.size(), target);
    requests_sent++;
    loop.add_timer(30, send_request);
  };
  send_request();
  bool was_connected = false;
  loop.add_timer(300, [&] {
    was_connected = agent.state() == State::Connected;
    answering = false;  // phase 2: keep asking, stop answering
  });
  loop.add_timer(900, [&] { loop.stop(); });
  loop.run();
  loop.unwatch(sock.fd());
  CHECK(was_connected);
  CHECK(requests_sent > 20);                   // requests kept arriving the whole time ...
  CHECK(agent.state() == State::Failed);       // ... and consent expired all the same
}

// ---- Step 18: DTLS, RTP and RTCP through the agent --------------------------------------------

// Hand-made packets. Only the first bytes matter to the agent; the rest is payload.
static Bytes fake_dtls() { return from_hex("16feff0000000000000000000401000000"); }      // handshake, ClientHello
static Bytes fake_rtp() { return from_hex("80e0123412345678deadbeef0102030405"); }       // pt 96, marker
static Bytes fake_rtcp() { return from_hex("80c90001deadbeef"); }                        // receiver report

struct Received {
  std::vector<PacketKind> kinds;
  std::vector<Bytes> packets;
  void attach(Agent& agent) {
    agent.on_data = [this](PacketKind k, const uint8_t* d, size_t n) {
      kinds.push_back(k);
      packets.emplace_back(d, d + n);
    };
  }
};

TEST(ice_data_flows_both_ways_on_the_selected_pair) {
  TwoAgents t;
  Received at_a, at_b;
  std::vector<SendResult> results;
  t.after_ms_300 = [&] {
    at_a.attach(*t.a);
    at_b.attach(*t.b);
    for (const Bytes& p : {fake_dtls(), fake_rtp(), fake_rtcp()}) results.push_back(t.a->send(p.data(), p.size()));
    Bytes back = fake_rtcp();
    results.push_back(t.b->send(back.data(), back.size()));
  };
  t.run(Role::Controlling, Role::Controlled);
  CHECK_EQ(results.size(), size_t(4));
  for (SendResult r : results) CHECK(r == SendResult::Ok);
  // B got A's three packets, sorted and byte for byte.
  CHECK_EQ(at_b.kinds.size(), size_t(3));
  if (at_b.kinds.size() == 3) {
    CHECK(at_b.kinds[0] == PacketKind::Dtls);
    CHECK(at_b.kinds[1] == PacketKind::Rtp);
    CHECK(at_b.kinds[2] == PacketKind::Rtcp);
    CHECK(at_b.packets[0] == fake_dtls());
    CHECK(at_b.packets[1] == fake_rtp());
    CHECK(at_b.packets[2] == fake_rtcp());
  }
  CHECK_EQ(at_a.kinds.size(), size_t(1));
  CHECK_EQ(t.a->data_stats().sent[size_t(PacketKind::Rtp)], 1u);
  CHECK_EQ(t.b->data_stats().received[size_t(PacketKind::Dtls)], 1u);
  CHECK_EQ(t.a->data_stats().received[size_t(PacketKind::Rtcp)], 1u);
  // The checks went on working next to the data: STUN never reaches on_data.
  CHECK_EQ(t.b->data_stats().received[size_t(PacketKind::Stun)], 0u);
  CHECK(t.logged("B <- DTLS handshake ClientHello"));
}

TEST(ice_send_is_refused_without_a_pair_and_for_bytes_that_are_not_media) {
  TwoAgents t;
  SendResult stun_shaped = SendResult::Ok, too_short = SendResult::Ok, junk = SendResult::Ok;
  t.after_ms_300 = [&] {
    Bytes looks_like_stun(20, 0);  // would be taken for a check at the other end
    stun_shaped = t.a->send(looks_like_stun.data(), looks_like_stun.size());
    Bytes rtp = fake_rtp();
    too_short = t.a->send(rtp.data(), 5);
    Bytes other = from_hex("4a000000000000000000000000000000");
    junk = t.a->send(other.data(), other.size());
  };
  t.run(Role::Controlling, Role::Controlled);
  CHECK(t.a->can_send());
  CHECK(stun_shaped == SendResult::NotAllowed);
  CHECK(too_short == SendResult::NotAllowed);
  CHECK(junk == SendResult::NotAllowed);
  CHECK_EQ(t.a->data_stats().refused, 3u);

  // An agent that has found no pair yet has nowhere to send.
  EventLoop loop;
  Agent::Config cfg;
  cfg.local = ice::random_credentials();
  cfg.gather.loopback_only = true;
  Agent lonely(loop, cfg);
  lonely.start();
  Bytes rtp = fake_rtp();
  CHECK(!lonely.can_send());
  CHECK(lonely.send(rtp.data(), rtp.size()) == SendResult::NoPair);
}

TEST(ice_send_stops_when_consent_expires) {
  TwoAgents t;
  t.consent_interval_ms = 40;
  t.consent_timeout_ms = 200;
  SendResult before = SendResult::NoPair;
  t.after_ms_300 = [&] {
    Bytes rtp = fake_rtp();
    before = t.a->send(rtp.data(), rtp.size());
    t.b.reset();  // the viewer vanishes
  };
  t.run(Role::Controlling, Role::Controlled, true, true, 900);
  CHECK(before == SendResult::Ok);
  CHECK(t.a->state() == State::Failed);
  // RFC 7675: the camera must not send one more media packet to that address.
  Bytes rtp = fake_rtp();
  CHECK(!t.a->can_send());
  CHECK(t.a->send(rtp.data(), rtp.size()) == SendResult::NoConsent);
}

TEST(ice_data_from_a_stranger_is_dropped_at_the_door) {
  TwoAgents t;
  Received at_b;
  t.after_ms_300 = [&] {
    at_b.attach(*t.b);
    // Someone who found B's port, but never passed an ICE check.
    UdpSocket stranger;
    CHECK(stranger.bind(0, "127.0.0.1"));
    SocketAddr target = t.b->gatherer().bases()[0]->local;
    for (const Bytes& p : {fake_dtls(), fake_rtp(), fake_rtcp()}) stranger.send_to(p.data(), p.size(), target);
    Bytes other = from_hex("4a000000000000000000000000000000");  // no protocol at all
    stranger.send_to(other.data(), other.size(), target);
  };
  t.run(Role::Controlling, Role::Controlled);
  CHECK(t.b->state() == State::Connected);
  CHECK_EQ(at_b.kinds.size(), size_t(0));  // no later layer saw a byte of it
  CHECK_EQ(t.b->data_stats().dropped_unproven, 3u);
  CHECK_EQ(t.b->data_stats().dropped_unknown, 1u);
  CHECK(t.logged("has not passed an ICE check"));
}

TEST(ice_data_is_accepted_from_a_proven_address_before_a_pair_is_selected) {
  // The browser may send its DTLS ClientHello as soon as ITS check succeeded,
  // before OUR check on that pair has finished. The peer here is a raw socket:
  // it sends one correctly signed request (so its address is proven), never
  // answers the agent's own checks (so the agent selects nothing), and then
  // sends a ClientHello.
  EventLoop loop;
  Agent::Config cfg;
  cfg.local = ice::random_credentials();
  cfg.role = Role::Controlled;
  cfg.gather.loopback_only = true;
  Agent agent(loop, cfg);
  Received got;
  got.attach(agent);
  agent.start();
  ice::Credentials peer = ice::random_credentials();
  agent.set_remote_credentials(peer.ufrag, peer.pwd);
  SocketAddr target = agent.gatherer().bases()[0]->local;

  UdpSocket sock;
  CHECK(sock.bind(0, "127.0.0.1"));
  Bytes our_key(cfg.local.pwd.begin(), cfg.local.pwd.end());
  Bytes hello = fake_dtls();
  sock.send_to(hello.data(), hello.size(), target);  // too early: nothing proven yet
  loop.add_timer(50, [&] {
    stun::Message m;
    m.type = stun::kBindingRequest;
    m.txid = stun::random_txid();
    m.attrs.push_back(stun::make_username(cfg.local.ufrag + ":" + peer.ufrag));
    m.attrs.push_back(stun::make_u32(stun::kAttrPriority, ice::priority(CandidateType::Prflx, 65535)));
    m.attrs.push_back(stun::make_u64(stun::kAttrIceControlling, 1));
    Bytes out = stun::serialize(m, stun::Seal{&our_key, true});
    sock.send_to(out.data(), out.size(), target);
  });
  loop.add_timer(100, [&] { sock.send_to(hello.data(), hello.size(), target); });
  loop.add_timer(200, [&] { loop.stop(); });
  loop.run();

  CHECK(agent.state() != State::Connected);        // our own check was never answered
  CHECK(agent.selected() == nullptr);
  CHECK_EQ(agent.data_stats().dropped_unproven, 1u);  // the first ClientHello
  CHECK_EQ(got.kinds.size(), size_t(1));              // the second one, after the signed request
  if (!got.kinds.empty()) CHECK(got.kinds[0] == PacketKind::Dtls);
  // Receiving early is fine; SENDING still needs a selected pair and consent.
  CHECK(agent.send(hello.data(), hello.size()) == SendResult::NoPair);
}

TEST(ice_whoever_hears_selected_can_send_at_once) {
  // Step 20: DTLS starts the moment a pair is selected; its first packet must go out.
  TwoAgents t;
  std::vector<SendResult> first;
  t.on_created = [&] {
    t.a->on_selected = [&](const Agent::Pair&) {
      Bytes rtp = fake_rtp();
      first.push_back(t.a->send(rtp.data(), rtp.size()));
    };
  };
  t.run(Role::Controlling, Role::Controlled);
  CHECK(!first.empty());
  if (!first.empty()) CHECK(first[0] == SendResult::Ok);
}
