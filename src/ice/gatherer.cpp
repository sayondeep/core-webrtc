#include "ice/gatherer.h"

#include <map>
#include <mutex>

#include "platform/platform.h"

namespace wr::ice {

// Step 38b — STUN server names, resolved once per DEVICE, not once per session.
// SocketAddr::resolve blocks the event loop; with several viewers that means
// every viewer's video while a new one starts. lwIP keeps answers too, but
// not failures: with the DNS server unreachable each new session would block
// for the whole DNS timeout (seconds). So: answers kept 10 minutes, failures
// 30 s. One process-wide table (all sessions share the device's network).
static std::optional<SocketAddr> resolve_cached(const std::string& host, uint16_t port, bool& cached, int64_t& took_ms) {
  struct Entry {
    std::optional<SocketAddr> addr;
    int64_t until_ms;
  };
  static std::mutex mutex;
  static std::map<std::string, Entry> table;
  const std::string key = host + ":" + std::to_string(port);
  const int64_t now = platform::now_us() / 1000;
  {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = table.find(key);
    if (it != table.end() && it->second.until_ms > now) {
      cached = true;
      took_ms = 0;
      return it->second.addr;
    }
  }
  cached = false;
  const int64_t t0 = platform::now_us();
  std::optional<SocketAddr> addr = SocketAddr::resolve(host, port);  // BLOCKING
  took_ms = (platform::now_us() - t0) / 1000;
  std::lock_guard<std::mutex> lock(mutex);
  if (table.size() > 16) table.clear();  // a handful of servers per device; bounded anyway
  table[key] = Entry{addr, now + (addr ? 10 * 60 * 1000 : 30 * 1000)};
  return addr;
}

Gatherer::~Gatherer() {
  for (auto& b : bases_) loop_.unwatch(b->socket.fd());
  for (auto& t : transactions_)
    if (t.timer) loop_.cancel_timer(t.timer);
  for (EventLoop::TimerId id : timers_) loop_.cancel_timer(id);
}

void Gatherer::start(const GatherConfig& config) {
  if (config.policy == TransportPolicy::Relay) {
    // Only TURN relay candidates are allowed, and TURN comes in Step 32.
    log("transport policy \"relay\": no host or srflx candidates (TURN not implemented yet)");
    timers_.push_back(loop_.add_timer(0, [this] { check_done(); }));
    return;
  }

  // ---- 1. bases = host candidates --------------------------------------------------
  std::vector<platform::LocalAddress> addrs;
  if (config.loopback_only) addrs.push_back({"lo", "127.0.0.1"});
  else addrs = platform::local_ipv4_addresses();
  if (addrs.empty()) log("no usable network interface (not connected?)");
  for (const platform::LocalAddress& a : addrs) {
    auto base = std::make_unique<Base>();
    base->interface = a.interface;
    if (!base->socket.bind(0, a.ip)) continue;  // port 0: the OS picks a free port
    base->local = base->socket.local_addr();
    size_t index = bases_.size();
    loop_.watch_readable(base->socket.fd(), [this, index] { read(index); });

    Candidate c;
    c.type = CandidateType::Host;
    c.address = a.ip;
    c.port = base->local.port();
    // First interface 65535, next 65534, ...: every candidate gets its own priority.
    c.priority = priority(CandidateType::Host, uint16_t(65535 - index));
    c.foundation = make_foundation(CandidateType::Host, a.ip, "");
    log("base " + std::to_string(index) + ": " + a.interface + " " + base->local.to_string());
    bases_.push_back(std::move(base));
    // Report it from the loop, not from inside start(): the caller is still busy
    // (sending its offer/answer) and a callback now would re-enter it.
    timers_.push_back(loop_.add_timer(0, [this, c] { emit(c); }));
  }

  // ---- 2. one STUN transaction per (base, server) ----------------------------------------
  for (const StunServer& s : config.stun_servers) {
    std::string name = s.host + ":" + std::to_string(s.port);
    // A BLOCKING DNS lookup the first time (nothing else on the loop runs
    // meanwhile), then from the device's table: see resolve_cached().
    bool cached = false;
    int64_t dns_ms = 0;
    auto server = resolve_cached(s.host, s.port, cached, dns_ms);
    if (!cached && dns_ms >= 10) log("DNS: " + s.host + " took " + std::to_string(dns_ms) + " ms (the loop was blocked)");
    if (!server || server->family() != AF_INET) {
      log("STUN server " + name + ": no IPv4 address, skipped");
      continue;
    }
    for (size_t b = 0; b < bases_.size(); b++) {
      Transaction t;
      t.base = b;
      t.server = *server;
      t.server_name = name;
      transactions_.push_back(t);
    }
  }
  // Pacing: transaction i starts at i * Ta.
  for (size_t i = 0; i < transactions_.size(); i++)
    timers_.push_back(loop_.add_timer(int64_t(i) * kPacingMs, [this, i] { send_request(i); }));

  // ---- 3. nothing to wait for? done right after the host candidates --------------------
  timers_.push_back(loop_.add_timer(0, [this] { check_done(); }));
}

void Gatherer::send_request(size_t i) {
  Transaction& t = transactions_[i];
  if (t.finished) return;
  if (t.sends == kMaxSends) {  // the last wait expired too
    log("STUN " + t.server_name + " from " + bases_[t.base]->local.to_string() + ": no answer after " +
        std::to_string(kMaxSends) + " sends, giving up");
    finish(t);
    check_done();
    return;
  }
  if (t.sends == 0) {
    // One transaction id for all retransmissions: a late answer to the first
    // send still matches (RFC 8489 §6.2.1).
    t.txid = stun::random_txid();
    t.first_sent_ms = platform::now_ms();
  }
  Bytes req = stun::build_binding_request(t.txid);
  bases_[t.base]->socket.send_to(req.data(), req.size(), t.server);
  t.sends++;
  if (t.sends > 1)
    log("STUN " + t.server_name + " from " + bases_[t.base]->local.to_string() + ": retransmit #" +
        std::to_string(t.sends - 1));
  t.timer = loop_.add_timer(t.rto_ms, [this, i] {
    transactions_[i].timer = 0;
    send_request(i);
  });
  t.rto_ms *= 2;
}

void Gatherer::read(size_t base) {
  uint8_t buf[1500];
  SocketAddr from;
  long n;
  while ((n = bases_[base]->socket.recv_from(buf, sizeof buf, from)) >= 0) {
    // A reply to one of our gathering requests? Same base, same server, same txid.
    auto m = stun::parse(buf, size_t(n));
    bool handled = false;
    if (m && (m->type == stun::kBindingSuccess || m->type == stun::kBindingError)) {
      for (Transaction& t : transactions_) {
        if (t.finished || t.base != base || t.txid != m->txid || t.server != from) continue;
        handle_reply(t, *m);  // may report a srflx candidate ...
        check_done();         // ... and only then "end of candidates"
        handled = true;
        break;
      }
    }
    if (!handled && on_packet) on_packet(base, buf, size_t(n), from);
  }
}

void Gatherer::handle_reply(Transaction& t, const stun::Message& m) {
  const Base& base = *bases_[t.base];
  std::string from = "STUN " + t.server_name + " from " + base.local.to_string();
  int64_t rtt = platform::now_ms() - t.first_sent_ms;

  if (m.type == stun::kBindingError) {
    std::string reason;
    int code = 0;
    if (const stun::Attribute* a = m.find(stun::kAttrErrorCode)) code = stun::decode_error_code(*a, &reason).value_or(0);
    log(from + ": error " + std::to_string(code) + " " + reason);
    finish(t);
    return;
  }

  std::optional<stun::Address> mapped;
  if (const stun::Attribute* a = m.find(stun::kAttrXorMappedAddress)) mapped = stun::decode_xor_address(*a, m.txid);
  else if (const stun::Attribute* a = m.find(stun::kAttrMappedAddress)) mapped = stun::decode_plain_address(*a);
  finish(t);
  if (!mapped || mapped->family != 4) {
    log(from + ": answer without a usable IPv4 mapped address");
    return;
  }
  log(from + ": the NAT shows us as " + mapped->to_string() + "  (" + std::to_string(rtt) + " ms)");

  // Redundant (RFC 8445 §5.1.3): same address as the base = no NAT in between.
  if (mapped->ip == base.local.ip() && mapped->port == base.local.port()) {
    log("   = the base itself: no NAT, srflx dropped as redundant");
    return;
  }
  for (const Candidate& c : candidates_) {
    if (c.type == CandidateType::Srflx && c.address == mapped->ip && c.port == mapped->port) {
      log("   same as an earlier srflx: dropped");
      return;
    }
  }

  Candidate c;
  c.type = CandidateType::Srflx;
  c.address = mapped->ip;
  c.port = mapped->port;
  c.related_address = base.local.ip();  // the base: where the packet really left from
  c.related_port = base.local.port();
  c.priority = priority(CandidateType::Srflx, uint16_t(65535 - t.base));
  c.foundation = make_foundation(CandidateType::Srflx, base.local.ip(), t.server.ip());
  emit(c);
}

void Gatherer::finish(Transaction& t) {
  t.finished = true;
  if (t.timer) loop_.cancel_timer(t.timer);
  t.timer = 0;
}

void Gatherer::emit(const Candidate& c) {
  candidates_.push_back(c);
  if (on_candidate) on_candidate(c);
}

void Gatherer::check_done() {
  if (done_) return;
  for (const Transaction& t : transactions_)
    if (!t.finished) return;
  // Host candidates are emitted by 0 ms timers queued before this check, so
  // they are out already.
  if (candidates_.size() < bases_.size()) return;
  done_ = true;
  log("gathering complete: " + std::to_string(candidates_.size()) + " candidate(s)");
  if (on_done) on_done();
}

}  // namespace wr::ice
