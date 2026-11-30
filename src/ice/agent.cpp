#include "ice/agent.h"

#include "platform/platform.h"

namespace wr::ice {

const char* role_name(Role r) { return r == Role::Controlling ? "controlling" : "controlled"; }

const char* state_name(PairState s) {
  switch (s) {
    case PairState::Waiting: return "waiting";
    case PairState::InProgress: return "in-progress";
    case PairState::Succeeded: return "succeeded";
    case PairState::Failed: return "failed";
  }
  return "?";
}

Agent::Agent(EventLoop& loop, Config config)
    : loop_(loop), config_(std::move(config)), role_(config_.role), gatherer_(loop) {
  // The tie-breaker: 64 random bits, fixed for the life of the session (§5.2).
  uint8_t r[8];
  platform::fill_random(r, sizeof r);
  for (uint8_t b : r) tie_breaker_ = tie_breaker_ << 8 | b;
  // Short-term credential (RFC 8489 §9.1.1 / Step 7): the HMAC key IS the password.
  local_key_.assign(config_.local.pwd.begin(), config_.local.pwd.end());

  gatherer_.on_candidate = [this](const Candidate& c) {
    if (on_candidate) on_candidate(c);
  };
  gatherer_.on_done = [this] {
    if (on_gathering_done) on_gathering_done();
  };
  gatherer_.on_log = [this](const std::string& s) { log(s); };
  // Everything on our sockets that is not a gathering reply comes here.
  gatherer_.on_packet = [this](size_t base, const uint8_t* d, size_t n, const SocketAddr& from) {
    on_packet(base, d, n, from);
  };
}

Agent::~Agent() {
  if (ticker_) loop_.cancel_timer(ticker_);
  for (Pair& p : pairs_)
    if (p.timer) loop_.cancel_timer(p.timer);
}

void Agent::start() {
  log(std::string("we are the ") + role_name(role_) + " agent");
  gatherer_.start(config_.gather);
}

void Agent::set_remote_credentials(const std::string& ufrag, const std::string& pwd) {
  remote_ufrag_ = ufrag;
  remote_key_.assign(pwd.begin(), pwd.end());
  arm_ticker();  // pairs learned from early requests can be checked now
}

size_t Agent::succeeded_pairs() const {
  size_t n = 0;
  for (const Pair& p : pairs_) n += p.state == PairState::Succeeded;
  return n;
}

std::string Agent::describe(const Pair& p) const {
  const RemoteCandidate& r = remotes_[p.remote];
  return gatherer_.bases()[p.base]->local.to_string() + " -> " + r.addr.to_string() + " (" +
         type_name(r.candidate.type) + ")";
}

// ---------------------------------------------------------------- candidates and pairs

bool Agent::add_remote_candidate(const Candidate& c, std::string* why) {
  auto no = [&](const char* w) {
    if (why) *why = w;
    return false;
  };
  if (c.transport != "udp") return no("not UDP");
  if (c.component != 1) return no("not component 1 (RTCP is multiplexed)");
  if (c.port == 0) return no("port 0");
  // No DNS here: only a literal address is accepted (see SocketAddr::from_ipv4).
  auto addr = SocketAddr::from_ipv4(c.address, c.port);
  if (!addr) return no("not an IPv4 address (an mDNS name or IPv6)");
  for (const RemoteCandidate& r : remotes_)
    if (r.addr == *addr) return true;  // known already, perhaps learned as prflx
  if (remotes_.size() >= kMaxRemoteCandidates) return no("too many remote candidates");
  add_remote(c, *addr);
  return true;
}

size_t Agent::add_remote(const Candidate& c, const SocketAddr& addr) {
  size_t index = remotes_.size();
  remotes_.push_back({c, addr});
  // Pair it with every local base. (A srflx local candidate is not paired on
  // its own: a check "from" it leaves from its base anyway — RFC 8445 §6.1.2.4
  // calls this pruning.)
  for (size_t b = 0; b < gatherer_.bases().size() && pairs_.size() < kMaxPairs; b++) {
    Pair p;
    p.base = b;
    p.remote = index;
    pairs_.push_back(p);
    pairs_.back().priority = priority_of(pairs_.back());
  }
  arm_ticker();
  return index;
}

Agent::Pair* Agent::find_pair(size_t base, size_t remote) {
  for (Pair& p : pairs_)
    if (p.base == base && p.remote == remote) return &p;
  return nullptr;
}

uint64_t Agent::priority_of(const Pair& p) const {
  uint32_t local = local_priority(p.base, CandidateType::Host);
  uint32_t remote = remotes_[p.remote].candidate.priority;
  return role_ == Role::Controlling ? pair_priority(local, remote) : pair_priority(remote, local);
}

void Agent::switch_role(Role r, const char* why) {
  if (role_ == r) return;
  role_ = r;
  log(std::string("role conflict (") + why + "): we are now the " + role_name(r) + " agent");
  // G and D swap, so every pair priority changes (§7.3.1.1).
  for (Pair& p : pairs_) p.priority = priority_of(p);
}

// ---------------------------------------------------------------- sending checks

void Agent::trigger(Pair& p) {
  // §7.3.1.4. Succeeded: nothing to learn. In-Progress: our request is on its
  // way already (the RFC cancels and re-sends it; keeping it is simpler).
  if (p.state == PairState::Succeeded || p.state == PairState::InProgress) return;
  p.state = PairState::Waiting;  // also revives a Failed pair: the path works after all
  if (!p.trigger_queued) {
    p.trigger_queued = true;
    triggered_.push_back(size_t(&p - pairs_.data()));
  }
  arm_ticker();
}

void Agent::arm_ticker() {
  if (ticker_ || remote_key_.empty()) return;  // running already / cannot sign a request yet
  bool work = false;
  for (const Pair& p : pairs_) work |= p.state == PairState::Waiting;
  if (!work) return;
  ticker_ = loop_.add_timer(kPacingMs, [this] { tick(); });
}

void Agent::tick() {
  ticker_ = 0;
  // 1. A triggered check goes first (§6.1.4.2) ...
  size_t pick = pairs_.size();
  while (!triggered_.empty() && pick == pairs_.size()) {
    size_t i = triggered_.front();
    triggered_.erase(triggered_.begin());
    pairs_[i].trigger_queued = false;
    if (pairs_[i].state == PairState::Waiting) pick = i;
  }
  // 2. ... otherwise the Waiting pair with the highest priority.
  if (pick == pairs_.size()) {
    for (size_t i = 0; i < pairs_.size(); i++) {
      if (pairs_[i].state != PairState::Waiting) continue;
      if (pick == pairs_.size() || pairs_[i].priority > pairs_[pick].priority) pick = i;
    }
  }
  if (pick == pairs_.size()) return;  // nothing to do: the ticker sleeps until arm_ticker()
  send_check(pick, false);
  arm_ticker();
}

void Agent::send_check(size_t index, bool retransmit) {
  Pair& p = pairs_[index];
  if (!retransmit) {
    p.txid = stun::random_txid();
    p.sends = 0;
    p.first_sent_ms = platform::now_ms();
    p.state = PairState::InProgress;
    p.sent_as = role_;
    log("check   " + describe(p) + "  ->  Binding Request as " + role_name(role_));
  }

  stun::Message req;
  req.type = stun::kBindingRequest;
  req.txid = p.txid;  // retransmissions are the SAME request, bit for bit
  // USERNAME = "<receiver's ufrag>:<sender's ufrag>" (§7.2.2)
  req.attrs.push_back(stun::make_username(remote_ufrag_ + ":" + config_.local.ufrag));
  // PRIORITY: the priority this address would have as a peer-reflexive candidate,
  // in case the receiver has never heard of it (§7.1.1).
  req.attrs.push_back(stun::make_u32(stun::kAttrPriority, local_priority(p.base, CandidateType::Prflx)));
  req.attrs.push_back(stun::make_u64(
      p.sent_as == Role::Controlling ? stun::kAttrIceControlling : stun::kAttrIceControlled, tie_breaker_));
  // Signed with THEIR password, then FINGERPRINT (needed to tell STUN from RTP/DTLS on one port).
  Bytes wire = stun::serialize(req, stun::Seal{&remote_key_, true});
  gatherer_.bases()[p.base]->socket.send_to(wire.data(), wire.size(), remotes_[p.remote].addr);
  p.sends++;

  // Next: re-send after RTO, 2*RTO, 4*RTO ...; after the last send wait 16*RTO and give up.
  int64_t wait = p.sends < kMaxSends ? kInitialRtoMs << (p.sends - 1) : kInitialRtoMs * 16;
  p.timer = loop_.add_timer(wait, [this, index] {
    Pair& q = pairs_[index];
    q.timer = 0;
    if (q.state != PairState::InProgress) return;
    if (q.sends >= kMaxSends) {
      q.state = PairState::Failed;
      log("FAILED  " + describe(q) + "  (no answer to " + std::to_string(kMaxSends) + " requests)");
      return;
    }
    send_check(index, true);
  });
}

// ---------------------------------------------------------------- receiving

void Agent::on_packet(size_t base, const uint8_t* data, size_t len, const SocketAddr& from) {
  // RFC 7983: the first byte tells the protocols on this port apart.
  //   0..3 STUN, 20..63 DTLS, 128..191 RTP/RTCP.  (Routing them is Step 18.)
  if (len < stun::kHeaderSize || data[0] > 3) {
    if (++other_packets_ <= 3)
      log("packet from " + from.to_string() + ": " + std::to_string(len) + " bytes, first byte " +
          std::to_string(len ? data[0] : 0) +
          (len && data[0] >= 20 && data[0] <= 63 ? " = DTLS (Step 20)" : " (not STUN)"));
    return;
  }
  auto m = stun::parse(data, len);
  if (!m) return;
  // A wrong FINGERPRINT means "not really STUN" or corrupted: drop without a reply.
  if (stun::check_fingerprint(data, len) == stun::Fingerprint::Invalid) return;

  if (m->type == stun::kBindingRequest) handle_request(base, *m, data, len, from);
  else if (m->type == stun::kBindingSuccess || m->type == stun::kBindingError)
    handle_response(base, *m, data, len, from);
}

void Agent::reply_error(size_t base, const stun::Message& req, const SocketAddr& to, int code, const char* reason,
                        bool sign) {
  stun::Message resp;
  resp.type = stun::kBindingError;
  resp.txid = req.txid;
  resp.attrs.push_back(stun::make_error_code(code, reason));
  // Only sign when the sender proved it knows our password; never sign for strangers.
  Bytes wire = stun::serialize(resp, stun::Seal{sign ? &local_key_ : nullptr, true});
  gatherer_.bases()[base]->socket.send_to(wire.data(), wire.size(), to);
}

// A check from the peer: RFC 8445 §7.3.
void Agent::handle_request(size_t base, const stun::Message& m, const uint8_t* data, size_t len,
                           const SocketAddr& from) {
  // ---- 1. Is it from the peer we negotiated with? ----------------------------------------
  const stun::Attribute* user = m.find(stun::kAttrUsername);
  stun::Integrity mi = stun::check_integrity(data, len, local_key_);
  if (!user || mi == stun::Integrity::Absent) return reply_error(base, m, from, stun::kErrBadRequest, "Bad Request", false);
  std::string username(user->value.begin(), user->value.end());
  // "<our ufrag>:<their ufrag>". Their half is checked once we know it.
  std::string ours = config_.local.ufrag + ":";
  bool name_ok = username.compare(0, ours.size(), ours) == 0 &&
                 (remote_ufrag_.empty() || username.substr(ours.size()) == remote_ufrag_);
  if (!name_ok || mi != stun::Integrity::Valid) {
    log("request from " + from.to_string() + " REJECTED with 401: " +
        (name_ok ? "wrong MESSAGE-INTEGRITY (does not know our ice-pwd)" : "USERNAME \"" + username + "\" is not for us"));
    return reply_error(base, m, from, stun::kErrUnauthorized, "Unauthorized", false);
  }

  // ---- 2. Role conflict (§7.3.1.1): both controlling, or both controlled? -------------------
  const stun::Attribute* controlling = m.find(stun::kAttrIceControlling);
  const stun::Attribute* controlled = m.find(stun::kAttrIceControlled);
  if (role_ == Role::Controlling && controlling) {
    uint64_t theirs = stun::decode_u64(*controlling).value_or(0);
    if (tie_breaker_ >= theirs) {  // we win: they must switch
      log("role conflict: the peer also claims controlling; our tie-breaker is larger -> 487 to them");
      return reply_error(base, m, from, stun::kErrRoleConflict, "Role Conflict", true);
    }
    switch_role(Role::Controlled, "peer's tie-breaker is larger");
  } else if (role_ == Role::Controlled && controlled) {
    uint64_t theirs = stun::decode_u64(*controlled).value_or(0);
    if (tie_breaker_ < theirs) {
      log("role conflict: the peer also claims controlled; its tie-breaker is larger -> 487 to them");
      return reply_error(base, m, from, stun::kErrRoleConflict, "Role Conflict", true);
    }
    switch_role(Role::Controlling, "our tie-breaker is larger");
  }

  // ---- 3. Answer: "your request reached me, and it came from this address" -------------------
  stun::Message resp;
  resp.type = stun::kBindingSuccess;
  resp.txid = m.txid;
  resp.attrs.push_back(stun::make_xor_address(stun::Address{4, from.ip(), from.port()}, m.txid));
  Bytes wire = stun::serialize(resp, stun::Seal{&local_key_, true});  // signed with OUR password
  gatherer_.bases()[base]->socket.send_to(wire.data(), wire.size(), from);

  // ---- 4. Do we know this sender? If not: a peer-reflexive candidate (§7.3.1.3) ----------------
  size_t remote = remotes_.size();
  for (size_t i = 0; i < remotes_.size(); i++)
    if (remotes_[i].addr == from) remote = i;
  bool learned = false;
  if (remote == remotes_.size()) {
    if (from.family() != AF_INET || remotes_.size() >= kMaxRemoteCandidates) return;  // answered, not paired
    Candidate c;
    c.type = CandidateType::Prflx;
    c.address = from.ip();
    c.port = from.port();
    // Its priority is the PRIORITY attribute of the request — that is why checks carry one.
    const stun::Attribute* prio = m.find(stun::kAttrPriority);
    c.priority = prio ? stun::decode_u32(*prio).value_or(0) : 0;
    if (c.priority == 0) c.priority = ice::priority(CandidateType::Prflx, 65535);
    c.foundation = "prflx" + std::to_string(remotes_.size());
    remote = add_remote(c, from);
    learned = true;
  }

  // ---- 5. Count it, and test the same pair in OUR direction (triggered check, §7.3.1.4) --------
  Pair* p = find_pair(base, remote);
  if (!p) return;
  if (++p->requests_received == 1) {
    log("request " + describe(*p) + "  answered" + (learned ? "; sender was unknown: new peer-reflexive candidate" : "") +
        (m.find(stun::kAttrUseCandidate) ? "; carries USE-CANDIDATE (nomination, Step 17)" : ""));
    if (on_first_request) on_first_request(*p);
  }
  trigger(*p);
}

// The answer to one of our checks: RFC 8445 §7.2.5.
void Agent::handle_response(size_t base, const stun::Message& m, const uint8_t* data, size_t len,
                            const SocketAddr& from) {
  Pair* p = nullptr;
  for (Pair& q : pairs_)
    if (q.state == PairState::InProgress && q.base == base && q.txid == m.txid) p = &q;
  if (!p) return;  // late duplicate, or not ours

  auto stop_timer = [&] {
    if (p->timer) loop_.cancel_timer(p->timer);
    p->timer = 0;
  };

  // The answer must come from where the request went (§7.2.5.2.1) ...
  if (remotes_[p->remote].addr != from) {
    stop_timer();
    p->state = PairState::Failed;
    log("FAILED  " + describe(*p) + "  (answer came from another address: " + from.to_string() + ")");
    return;
  }
  // ... and be signed with THEIR password: only the real peer can do that.
  if (stun::check_integrity(data, len, remote_key_) != stun::Integrity::Valid) {
    log("answer for " + describe(*p) + " without valid MESSAGE-INTEGRITY: ignored");
    return;
  }

  if (m.type == stun::kBindingError) {
    std::string reason;
    int code = 0;
    if (const stun::Attribute* e = m.find(stun::kAttrErrorCode)) code = stun::decode_error_code(*e, &reason).value_or(0);
    stop_timer();
    if (code == stun::kErrRoleConflict) {
      // §7.2.5.1: switch (unless a request of theirs made us switch already) and try again.
      if (role_ == p->sent_as)
        switch_role(role_ == Role::Controlling ? Role::Controlled : Role::Controlling, "487 from the peer");
      p->state = PairState::Waiting;
      trigger(*p);
      return;
    }
    p->state = PairState::Failed;
    log("FAILED  " + describe(*p) + "  (error " + std::to_string(code) + " " + reason + ")");
    return;
  }

  stop_timer();
  p->state = PairState::Succeeded;
  p->rtt_ms = platform::now_ms() - p->first_sent_ms;
  std::string note;
  // XOR-MAPPED-ADDRESS: how the PEER saw our request arrive. If that is none of
  // our candidates, there is a NAT we did not know: a local peer-reflexive
  // candidate (§7.2.5.3.1).
  if (const stun::Attribute* a = m.find(stun::kAttrXorMappedAddress)) {
    if (auto mapped = stun::decode_xor_address(*a, m.txid)) {
      bool known = false;
      for (const Candidate& c : gatherer_.candidates()) known |= c.address == mapped->ip && c.port == mapped->port;
      if (!known) note = "; the peer sees us as " + mapped->to_string() + " (local peer-reflexive)";
    }
  }
  log("SUCCESS " + describe(*p) + "  rtt " + std::to_string(p->rtt_ms) + " ms" + note);
  if (on_pair_succeeded) on_pair_succeeded(*p);
}

}  // namespace wr::ice
