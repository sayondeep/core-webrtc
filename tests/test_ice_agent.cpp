// ICE connectivity-check tests (Step 16): two of OUR agents in one process, on
// 127.0.0.1, wired together the way signaling would wire them.

#include <string>

#include "core/loop.h"
#include "core/socket.h"
#include "ice/agent.h"
#include "stun/message.h"
#include "test.h"

using namespace wr;
using ice::Agent;
using ice::CandidateType;
using ice::PairState;
using ice::Role;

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
    a = std::make_unique<Agent>(loop, ca);
    b = std::make_unique<Agent>(loop, cb);
    a->on_log = [&](const std::string& s) { log.push_back("A " + s); };
    b->on_log = [&](const std::string& s) { log.push_back("B " + s); };
    a->on_candidate = [&, tell_b](const ice::Candidate& c) {
      if (tell_b) b->add_remote_candidate(c);
    };
    b->on_candidate = [&](const ice::Candidate& c) { a->add_remote_candidate(c); };
    a->start();
    b->start();
    a->set_remote_credentials(cred_b.ufrag, cred_b.pwd);
    b->set_remote_credentials(cred_a.ufrag, b_knows_pwd ? cred_a.pwd : std::string("wrongwrongwrongwrongwrong"));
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
  // Chrome's mDNS host candidate: no address we can send to.
  CHECK(!agent.add_remote_candidate(cand("candidate:1 1 udp 2113937151 ef3961f2-a1c9.local 59993 typ host"), &why));
  CHECK_EQ(why, std::string("not an IPv4 address (an mDNS name or IPv6)"));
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
