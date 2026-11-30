// ICE candidate tests (Step 15): priority, the SDP line, parsing what Chrome
// trickles, and a full gathering run against a tiny STUN server in the same loop.

#include <string>

#include "core/loop.h"
#include "core/socket.h"
#include "ice/candidate.h"
#include "ice/gatherer.h"
#include "platform/platform.h"
#include "stun/message.h"
#include "test.h"

using namespace wr;
using ice::Candidate;
using ice::CandidateType;

// ---- priority: RFC 8445 §5.1.2 -----------------------------------------------------

TEST(ice_priority_formula) {
  // type pref << 24 | local pref << 8 | (256 - component)
  CHECK_EQ(ice::priority(CandidateType::Host, 65535), 2130706431u);  // 0x7EFFFFFF: every browser's first host
  CHECK_EQ(ice::priority(CandidateType::Prflx, 65535), 1862270975u);
  CHECK_EQ(ice::priority(CandidateType::Srflx, 65535), 1694498815u);
  CHECK_EQ(ice::priority(CandidateType::Relay, 65535), 16777215u);
  CHECK_EQ(ice::priority(CandidateType::Host, 65535, 2), 2130706430u);  // RTCP component: one less
  // Any host beats any srflx, whatever the local preference.
  CHECK(ice::priority(CandidateType::Host, 0) > ice::priority(CandidateType::Srflx, 65535));
}

// ---- the SDP line: RFC 8839 §5.1 ----------------------------------------------------

TEST(ice_candidate_to_sdp) {
  Candidate h;
  h.foundation = "1";
  h.priority = 2130706431;
  h.address = "192.168.0.105";
  h.port = 50000;
  CHECK_EQ(h.to_sdp(), std::string("candidate:1 1 udp 2130706431 192.168.0.105 50000 typ host"));

  Candidate s = h;
  s.type = CandidateType::Srflx;
  s.foundation = "2";
  s.priority = 1694498815;
  s.address = "203.0.113.7";
  s.port = 61234;
  s.related_address = "192.168.0.105";
  s.related_port = 50000;
  CHECK_EQ(s.to_sdp(),
           std::string("candidate:2 1 udp 1694498815 203.0.113.7 61234 typ srflx raddr 192.168.0.105 rport 50000"));
}

TEST(ice_parse_chrome_mdns_host_candidate) {
  // Captured from Chrome in Step 14 (call.html log).
  auto c = ice::parse_candidate(
      "candidate:1063001240 1 udp 2113937151 ef3961f2-a1c9-4feb-957e-6d8f6f7014bc.local 59993 typ host "
      "generation 0 ufrag BlvS network-cost 999");
  CHECK(c.has_value());
  CHECK_EQ(c->foundation, std::string("1063001240"));
  CHECK_EQ(c->component, 1);
  CHECK_EQ(c->transport, std::string("udp"));
  CHECK_EQ(c->priority, 2113937151u);
  CHECK_EQ(c->address, std::string("ef3961f2-a1c9-4feb-957e-6d8f6f7014bc.local"));
  CHECK_EQ(int(c->port), 59993);
  CHECK(c->type == CandidateType::Host);
}

TEST(ice_parse_srflx_with_a_prefix_and_roundtrip) {
  std::string line = "candidate:2 1 UDP 1694498815 203.0.113.7 61234 typ srflx raddr 0.0.0.0 rport 0";
  auto c = ice::parse_candidate("a=" + line);
  CHECK(c.has_value());
  CHECK(c->type == CandidateType::Srflx);
  CHECK_EQ(c->transport, std::string("udp"));  // case-insensitive token, stored lower case
  CHECK_EQ(c->related_address, std::string("0.0.0.0"));  // Chrome hides the base this way
  auto again = ice::parse_candidate(c->to_sdp());
  CHECK(again.has_value());
  CHECK_EQ(again->to_sdp(), c->to_sdp());
}

TEST(ice_parse_rejects_malformed) {
  std::string why;
  CHECK(!ice::parse_candidate("candidate:1 1 udp 2130706431 10.0.0.1 5000 host", &why).has_value());  // no "typ"
  CHECK(!ice::parse_candidate("candidate:1 1 udp 2130706431 10.0.0.1 70000 typ host", &why).has_value());
  CHECK_EQ(why, std::string("bad port"));
  CHECK(!ice::parse_candidate("candidate:1 1 udp 12x 10.0.0.1 5000 typ host").has_value());
  CHECK(!ice::parse_candidate("candidate:1 1 udp 1 10.0.0.1 5000 typ magic").has_value());
  CHECK(!ice::parse_candidate("candidate:1 0 udp 1 10.0.0.1 5000 typ host").has_value());  // component 0
  CHECK(!ice::parse_candidate("1 1 udp 1 10.0.0.1 5000 typ host").has_value());
  CHECK(!ice::parse_candidate("candidate:" + std::string(600, 'x')).has_value());
}

TEST(ice_foundation_same_for_alike_candidates) {
  using ice::make_foundation;
  CHECK_EQ(make_foundation(CandidateType::Host, "192.168.0.5", ""), make_foundation(CandidateType::Host, "192.168.0.5", ""));
  CHECK(make_foundation(CandidateType::Host, "192.168.0.5", "") != make_foundation(CandidateType::Srflx, "192.168.0.5", "1.2.3.4"));
  CHECK(make_foundation(CandidateType::Srflx, "192.168.0.5", "1.2.3.4") !=
        make_foundation(CandidateType::Srflx, "192.168.0.5", "5.6.7.8"));
}

TEST(ice_local_addresses_skip_loopback_and_link_local) {
  for (const auto& a : platform::local_ipv4_addresses()) {
    CHECK(a.ip.compare(0, 4, "127.") != 0);
    CHECK(a.ip.compare(0, 8, "169.254.") != 0);
    CHECK(!a.interface.empty());
  }
}

// ---- gathering against a fake STUN server ----------------------------------------------
//
// The "server" is a UDP socket in the same event loop, on this machine's first
// interface. It answers every Binding Request with `mapped` — or, if mapped is
// unset, with the sender's real address (= no NAT).
struct GatherRun {
  std::vector<Candidate> got;
  bool done = false;
  bool after_done = false;  // a candidate reported after "end of candidates": a bug
  int requests = 0;
};

static bool run_gathering(const std::optional<stun::Address>& mapped, GatherRun& r) {
  auto addrs = platform::local_ipv4_addresses();
  if (addrs.empty()) return false;  // no network (e.g. the P4 test app: Wi-Fi not started)

  EventLoop loop;
  UdpSocket server;
  if (!server.bind(0, addrs[0].ip)) return false;
  SocketAddr server_addr = server.local_addr();
  loop.watch_readable(server.fd(), [&] {
    uint8_t buf[1500];
    SocketAddr from;
    long n;
    while ((n = server.recv_from(buf, sizeof buf, from)) >= 0) {
      auto req = stun::parse(buf, size_t(n));
      if (!req || req->type != stun::kBindingRequest) continue;
      r.requests++;
      stun::Message resp;
      resp.type = stun::kBindingSuccess;
      resp.txid = req->txid;
      stun::Address a = mapped ? *mapped : stun::Address{4, from.ip(), from.port()};
      resp.attrs.push_back(stun::make_xor_address(a, req->txid));
      Bytes out = stun::serialize(resp);
      server.send_to(out.data(), out.size(), from);
    }
  });

  ice::Gatherer g(loop);
  g.on_candidate = [&](const Candidate& c) {
    r.after_done |= r.done;
    r.got.push_back(c);
  };
  g.on_done = [&] { r.done = true; };  // keep running: nothing may follow "done"
  ice::GatherConfig cfg;
  cfg.stun_servers.push_back({server_addr.ip(), server_addr.port()});
  g.start(cfg);
  loop.add_timer(400, [&] { loop.stop(); });
  loop.run();
  loop.unwatch(server.fd());
  return true;
}

TEST(ice_gather_host_then_srflx_then_done) {
  GatherRun r;
  if (!run_gathering(stun::Address{4, "203.0.113.7", 61234}, r)) {
    std::printf("    (skipped: no network interface)\n");
    return;
  }
  CHECK(r.done);
  CHECK(!r.after_done);
  size_t bases = platform::local_ipv4_addresses().size();
  CHECK_EQ(r.requests, int(bases));  // one request per base, none lost on this machine
  // The fake NAT maps every base to the same address: the second srflx is dropped.
  CHECK_EQ(r.got.size(), bases + 1);
  CHECK(r.got[0].type == CandidateType::Host);  // hosts are reported first
  const Candidate& s = r.got.back();
  CHECK(s.type == CandidateType::Srflx);
  CHECK_EQ(s.address, std::string("203.0.113.7"));
  CHECK_EQ(int(s.port), 61234);
  CHECK(!s.related_address.empty());  // raddr = the base
  CHECK(s.priority < r.got[0].priority);
}

TEST(ice_gather_without_nat_drops_redundant_srflx) {
  GatherRun r;
  if (!run_gathering(std::nullopt, r)) {
    std::printf("    (skipped: no network interface)\n");
    return;
  }
  CHECK(r.done);
  for (const Candidate& c : r.got) CHECK(c.type == CandidateType::Host);  // mapped == base: redundant
}

TEST(ice_gather_relay_policy_gives_nothing_yet) {
  EventLoop loop;
  ice::Gatherer g(loop);
  int count = 0;
  bool done = false;
  g.on_candidate = [&](const Candidate&) { count++; };
  g.on_done = [&] {
    done = true;
    loop.stop();
  };
  ice::GatherConfig cfg;
  cfg.policy = ice::TransportPolicy::Relay;
  g.start(cfg);
  CHECK(!done);  // never from inside start()
  loop.add_timer(1000, [&] { loop.stop(); });
  loop.run();
  CHECK(done);
  CHECK_EQ(count, 0);
}
