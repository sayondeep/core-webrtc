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

const char* state_name(State s) {
  switch (s) {
    case State::New: return "new";
    case State::Checking: return "checking";
    case State::Connected: return "connected";
    case State::Failed: return "failed";
  }
  return "?";
}

const char* result_name(SendResult r) {
  switch (r) {
    case SendResult::Ok: return "ok";
    case SendResult::NoPair: return "no selected pair";
    case SendResult::NoConsent: return "no consent";
    case SendResult::NotAllowed: return "not DTLS, RTP or RTCP";
    case SendResult::SocketError: return "socket error";
    case SendResult::Busy: return "link busy";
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
  if (nominate_timer_) loop_.cancel_timer(nominate_timer_);
  if (consent_timer_) loop_.cancel_timer(consent_timer_);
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
  // Step 39: a browser's mDNS name ("<uuid>.local", ice/mdns.h). Resolved
  // on the side; the candidate joins the checks once its address is known.
  // (Until then the browser's own checks may already have taught us its
  // address as peer-reflexive: then nothing more happens.)
  if (mdns::is_mdns_name(c.address)) {
    if (!mdns_) {
      mdns_ = std::make_unique<mdns::Resolver>(loop_);
      mdns_->on_log = [this](const std::string& s) { log(s); };
      // Ask on the interface our checks leave from (the first base).
      if (!gatherer_.bases().empty()) mdns_->set_interface(gatherer_.bases()[0]->local.ip());
    }
    log("resolving " + c.to_string() + " with mDNS");
    mdns_->resolve(c.address, [this, c](const std::string&, const std::optional<std::string>& ip) {
      if (!ip) return;  // the resolver said why
      Candidate resolved = c;
      resolved.address = *ip;
      std::string why;
      if (!add_remote_candidate(resolved, &why)) log("mDNS-resolved " + resolved.to_string() + " not usable: " + why);
    });
    return true;
  }
  // Otherwise no DNS: only a literal address is accepted (see SocketAddr::from_ipv4).
  auto addr = SocketAddr::from_ipv4(c.address, c.port);
  if (!addr) return no("not an IPv4 address (IPv6?)");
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
  if (state_ == State::New && !pairs_.empty()) set_state(State::Checking);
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
  if (r == Role::Controlling) maybe_nominate();  // nominating is our job now
}

// ---------------------------------------------------------------- sending checks

void Agent::trigger(Pair& p) {
  // §7.3.1.4. Succeeded: nothing to learn. In-Progress: our request is on its
  // way already (the RFC cancels and re-sends it; keeping it is simpler).
  if (p.state == PairState::Succeeded || p.state == PairState::InProgress) return;
  p.state = PairState::Waiting;  // also revives a Failed pair: the path works after all
  if (state_ == State::Failed && selected_ == SIZE_MAX) set_state(State::Checking);
  if (!p.trigger_queued) {
    p.trigger_queued = true;
    triggered_.push_back(size_t(&p - pairs_.data()));
  }
  arm_ticker();
}

void Agent::arm_ticker() {
  if (ticker_ || remote_key_.empty()) return;  // running already / cannot sign a request yet
  // Once a pair is selected, ordinary checks stop (§8.1.2); triggered ones go on.
  bool work = !triggered_.empty();
  if (selected_ == SIZE_MAX)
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
  if (pick == pairs_.size() && selected_ == SIZE_MAX) {
    for (size_t i = 0; i < pairs_.size(); i++) {
      if (pairs_[i].state != PairState::Waiting) continue;
      if (pick == pairs_.size() || pairs_[i].priority > pairs_[pick].priority) pick = i;
    }
  }
  if (pick == pairs_.size()) return;  // nothing to do: the ticker sleeps until arm_ticker()
  send_check(pick, false);
  arm_ticker();
}

Bytes Agent::build_request(const Pair& p, const stun::TransactionId& txid, Role as, bool use_candidate) const {
  stun::Message req;
  req.type = stun::kBindingRequest;
  req.txid = txid;
  // USERNAME = "<receiver's ufrag>:<sender's ufrag>" (§7.2.2)
  req.attrs.push_back(stun::make_username(remote_ufrag_ + ":" + config_.local.ufrag));
  // PRIORITY: the priority this address would have as a peer-reflexive candidate,
  // in case the receiver has never heard of it (§7.1.1).
  req.attrs.push_back(stun::make_u32(stun::kAttrPriority, local_priority(p.base, CandidateType::Prflx)));
  req.attrs.push_back(
      stun::make_u64(as == Role::Controlling ? stun::kAttrIceControlling : stun::kAttrIceControlled, tie_breaker_));
  // USE-CANDIDATE: no value, its presence is the message (§7.1.2). Controlling only.
  if (use_candidate) req.attrs.push_back(stun::Attribute{stun::kAttrUseCandidate, {}});
  // Signed with THEIR password, then FINGERPRINT (needed to tell STUN from RTP/DTLS on one port).
  return stun::serialize(req, stun::Seal{&remote_key_, true});
}

void Agent::send_check(size_t index, bool retransmit, bool use_candidate) {
  Pair& p = pairs_[index];
  if (!retransmit) {
    p.txid = stun::random_txid();
    p.sends = 0;
    p.first_sent_ms = platform::now_ms();
    p.in_flight = true;
    p.tx_use_candidate = use_candidate;
    p.sent_as = role_;
    // A nomination request goes out on a pair that has Succeeded already; it stays Succeeded.
    if (p.state != PairState::Succeeded) p.state = PairState::InProgress;
    log(std::string(use_candidate ? "NOMINATE " : "check   ") + describe(p) + "  ->  Binding Request as " +
        role_name(role_) + (use_candidate ? " with USE-CANDIDATE" : ""));
  }

  // Retransmissions are the SAME request, bit for bit (same txid, same attributes).
  Bytes wire = build_request(p, p.txid, p.sent_as, p.tx_use_candidate);
  gatherer_.bases()[p.base]->socket.send_to(wire.data(), wire.size(), remotes_[p.remote].addr);
  p.sends++;

  // Next: re-send after RTO, 2*RTO, 4*RTO ...; after the last send wait 16*RTO and give up.
  int64_t wait = p.sends < kMaxSends ? kInitialRtoMs << (p.sends - 1) : kInitialRtoMs * 16;
  p.timer = loop_.add_timer(wait, [this, index] {
    Pair& q = pairs_[index];
    q.timer = 0;
    if (!q.in_flight) return;
    if (q.sends >= kMaxSends) {
      q.in_flight = false;
      q.state = PairState::Failed;
      log("FAILED  " + describe(q) + "  (no answer to " + std::to_string(kMaxSends) + " requests)");
      if (q.tx_use_candidate) {  // our nomination died with it: pick another pair
        nominating_ = false;
        maybe_nominate();
      }
      update_state();
      return;
    }
    send_check(index, true);
  });
}

// ---------------------------------------------------------------- receiving

void Agent::on_packet(size_t base, const uint8_t* data, size_t len, const SocketAddr& from) {
  // Step 18 — RFC 7983: the first byte tells the protocols on this port apart (demux.h).
  PacketKind kind = classify(data, len);
  switch (kind) {
    case PacketKind::Stun:
      handle_stun(base, data, len, from);
      break;
    case PacketKind::Dtls:
    case PacketKind::Rtp:
    case PacketKind::Rtcp:
      handle_data(base, kind, data, len, from);
      break;
    case PacketKind::Unknown:
      data_stats_.dropped_unknown++;
      if (drops_logged_++ < kLogFirst)
        log("dropped " + describe_packet(data, len) + " from " + from.to_string() + ": no protocol we speak");
      break;
  }
}

void Agent::handle_stun(size_t base, const uint8_t* data, size_t len, const SocketAddr& from) {
  auto m = stun::parse(data, len);
  if (!m) return;
  // A wrong FINGERPRINT means "not really STUN" or corrupted: drop without a reply.
  if (stun::check_fingerprint(data, len) == stun::Fingerprint::Invalid) return;

  if (m->type == stun::kBindingRequest) handle_request(base, *m, data, len, from);
  else if (m->type == stun::kBindingSuccess || m->type == stun::kBindingError)
    handle_response(base, *m, data, len, from);
}

// ---------------------------------------------------------------------------
// Step 18 — DTLS, RTP and RTCP: in only from the proven peer, out only with consent
// ---------------------------------------------------------------------------

void Agent::handle_data(size_t base, PacketKind kind, const uint8_t* data, size_t len, const SocketAddr& from) {
  // Who sent it? Only an address that passed a signed STUN exchange counts.
  // The search is small: at most kMaxPairs entries.
  const Pair* pair = nullptr;
  for (const Pair& p : pairs_)
    if (p.base == base && p.proven() && remotes_[p.remote].addr == from) pair = &p;
  if (!pair) {
    data_stats_.dropped_unproven++;
    if (drops_logged_++ < kLogFirst)
      log("dropped " + describe_packet(data, len) + " from " + from.to_string() +
          ": that address has not passed an ICE check");
    return;
  }
  if (state_ == State::Failed) {  // the session is over: nothing is listening any more
    data_stats_.dropped_closed++;
    return;
  }
  size_t k = size_t(kind);
  data_stats_.received[k]++;
  if (data_logged_[k]++ < kLogFirst)
    log("<- " + describe_packet(data, len) + "  on " + describe(*pair) +
        (data_logged_[k] == kLogFirst ? "  (further " + std::string(kind_name(kind)) + " packets are only counted)" : ""));
  if (on_data) on_data(kind, data, len);
}

bool Agent::can_send() const {
  return selected_ != SIZE_MAX && state_ == State::Connected && platform::now_ms() < consent_expires_ms_;
}

SendResult Agent::send(const uint8_t* data, size_t len) {
  SendResult r = SendResult::Ok;
  PacketKind kind = classify(data, len);
  // The other end sorts by first byte too. A "media" packet that looks like
  // STUN there would be taken for a check, so it never leaves.
  if (kind == PacketKind::Stun || kind == PacketKind::Unknown) r = SendResult::NotAllowed;
  else if (selected_ == SIZE_MAX) r = SendResult::NoPair;
  // RFC 7675 §5.1: without fresh consent, not one more packet. The state turns
  // Failed at the next consent tick; the clock is checked here as well, so
  // nothing slips out in between.
  else if (state_ != State::Connected || platform::now_ms() >= consent_expires_ms_) r = SendResult::NoConsent;

  if (r == SendResult::Ok) {
    const Pair& p = pairs_[selected_];
    long n = gatherer_.bases()[p.base]->socket.send_to(data, len, remotes_[p.remote].addr);
    if (n == UdpSocket::kBusy) r = SendResult::Busy;
    else if (n < 0) r = SendResult::SocketError;
  }
  if (r == SendResult::Ok) data_stats_.sent[size_t(kind)]++;
  else if (r == SendResult::Busy) data_stats_.busy++;
  else data_stats_.refused++;
  return r;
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
        (m.find(stun::kAttrUseCandidate) ? "; carries USE-CANDIDATE" : ""));
    if (on_first_request) on_first_request(*p);
  }
  // ---- 6. Step 17: USE-CANDIDATE = "the controlling agent nominates this pair" (§7.3.1.5) -----
  if (m.find(stun::kAttrUseCandidate) && role_ == Role::Controlled && !p->nominated) {
    if (p->state == PairState::Succeeded) {
      p->nominated = true;
      log("nominated by the peer: " + describe(*p));
      select_best_nominated();
    } else {
      p->nominate_on_success = true;  // our own check on it must succeed first
    }
  }
  trigger(*p);
}

// The answer to one of our requests: RFC 8445 §7.2.5 (checks), RFC 7675 (consent).
void Agent::handle_response(size_t base, const stun::Message& m, const uint8_t* data, size_t len,
                            const SocketAddr& from) {
  // ---- a consent check on the selected pair? ---------------------------------------------------
  if (selected_ != SIZE_MAX) {
    const Pair& sel = pairs_[selected_];
    for (const stun::TransactionId& id : consent_txids_) {
      if (id != m.txid) continue;
      // Consent needs: the right sender, a SUCCESS, and their signature (RFC 7675 §5.1).
      if (base == sel.base && from == remotes_[sel.remote].addr && m.type == stun::kBindingSuccess &&
          stun::check_integrity(data, len, remote_key_) == stun::Integrity::Valid) {
        consent_expires_ms_ = platform::now_ms() + config_.consent_timeout_ms;
        if (++consent_answered_ == 1) log("consent: first check answered; repeating every ~" +
                                          std::to_string(config_.consent_interval_ms) + " ms");
      }
      return;
    }
  }

  Pair* p = nullptr;
  for (Pair& q : pairs_)
    if (q.in_flight && q.base == base && q.txid == m.txid) p = &q;
  if (!p) return;  // late duplicate, or not ours

  auto finish = [&] {
    if (p->timer) loop_.cancel_timer(p->timer);
    p->timer = 0;
    p->in_flight = false;
  };

  // The answer must come from where the request went (§7.2.5.2.1) ...
  if (remotes_[p->remote].addr != from) {
    finish();
    p->state = PairState::Failed;
    log("FAILED  " + describe(*p) + "  (answer came from another address: " + from.to_string() + ")");
    update_state();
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
    finish();
    bool was_nomination = p->tx_use_candidate;
    if (was_nomination) nominating_ = false;
    if (code == stun::kErrRoleConflict) {
      // §7.2.5.1: switch (unless a request of theirs made us switch already) and try again.
      if (role_ == p->sent_as)
        switch_role(role_ == Role::Controlling ? Role::Controlled : Role::Controlling, "487 from the peer");
      if (p->state != PairState::Succeeded) {
        p->state = PairState::Waiting;
        trigger(*p);
      }
      return;
    }
    p->state = PairState::Failed;
    log("FAILED  " + describe(*p) + "  (error " + std::to_string(code) + " " + reason + ")");
    if (was_nomination) maybe_nominate();
    update_state();
    return;
  }

  finish();
  bool first_success = p->state != PairState::Succeeded;
  p->state = PairState::Succeeded;

  if (p->tx_use_candidate) {
    // Our USE-CANDIDATE request was answered: the pair is nominated on both sides.
    nominating_ = false;
    p->nominated = true;
    log("nomination answered: " + describe(*p));
    select_best_nominated();
    return;
  }
  if (!first_success) return;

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

  // Step 17: who nominates?
  if (role_ == Role::Controlled && p->nominate_on_success) {
    p->nominated = true;  // they asked earlier; now both directions work
    log("nominated by the peer: " + describe(*p));
    select_best_nominated();
  } else {
    maybe_nominate();
  }
}

// ---------------------------------------------------------------- Step 17: state, nomination, consent

void Agent::set_state(State s) {
  if (state_ == s) return;
  state_ = s;
  log(std::string("state -> ") + state_name(s));
  if (on_state) on_state(s);
}

void Agent::update_state() {
  if (selected_ != SIZE_MAX || pairs_.empty()) return;  // with a selected pair, only consent decides
  for (const Pair& p : pairs_)
    if (p.state != PairState::Failed) return;
  set_state(State::Failed);  // every pair failed (a later triggered check can revive it)
}

void Agent::maybe_nominate() {
  if (role_ != Role::Controlling || nominating_ || selected_ != SIZE_MAX || succeeded_pairs() == 0) return;
  nominating_ = true;
  // Regular nomination (§8.1.1): do not grab the first pair that works; give
  // checks on better pairs a moment to finish.
  nominate_timer_ = loop_.add_timer(config_.nomination_delay_ms, [this] {
    nominate_timer_ = 0;
    nominate();
  });
}

void Agent::nominate() {
  size_t best = pairs_.size();
  for (size_t i = 0; i < pairs_.size(); i++) {
    if (pairs_[i].state != PairState::Succeeded || pairs_[i].in_flight) continue;
    if (best == pairs_.size() || pairs_[i].priority > pairs_[best].priority) best = i;
  }
  if (role_ != Role::Controlling || best == pairs_.size()) {
    nominating_ = false;
    return;
  }
  send_check(best, false, /*use_candidate=*/true);
}

void Agent::select_best_nominated() {
  size_t best = SIZE_MAX;
  for (size_t i = 0; i < pairs_.size(); i++) {
    if (!pairs_[i].nominated || pairs_[i].state != PairState::Succeeded) continue;
    if (best == SIZE_MAX || pairs_[i].priority > pairs_[best].priority) best = i;
  }
  if (best == SIZE_MAX || best == selected_) return;
  selected_ = best;
  log("SELECTED " + describe(pairs_[best]) + "  <- media will use this pair");
  // Consent starts with the answer we just got (RFC 7675 §5.1), then must be
  // renewed. Set BEFORE telling anyone: whoever reacts to "selected" by
  // sending (DTLS, Step 20) needs it already.
  consent_expires_ms_ = platform::now_ms() + config_.consent_timeout_ms;
  set_state(State::Connected);
  if (on_selected) on_selected(pairs_[best]);
  if (!consent_timer_)
    consent_timer_ = loop_.add_timer(config_.consent_interval_ms, [this] { consent_tick(); });
}

void Agent::consent_tick() {
  consent_timer_ = 0;
  if (selected_ == SIZE_MAX || state_ != State::Connected) return;
  if (platform::now_ms() >= consent_expires_ms_) {
    log("consent EXPIRED: no signed answer for " + std::to_string(config_.consent_timeout_ms) +
        " ms -> we must stop sending to " + remotes_[pairs_[selected_].remote].addr.to_string());
    set_state(State::Failed);
    return;
  }
  // One fresh request, never retransmitted: the next tick sends a new one anyway.
  const Pair& p = pairs_[selected_];
  stun::TransactionId txid = stun::random_txid();
  consent_txids_.push_back(txid);
  if (consent_txids_.size() > 8) consent_txids_.erase(consent_txids_.begin());
  Bytes wire = build_request(p, txid, role_, false);
  gatherer_.bases()[p.base]->socket.send_to(wire.data(), wire.size(), remotes_[p.remote].addr);
  consent_sent_++;

  // Randomise 0.8 .. 1.2 x the interval, so many sessions do not tick in step (RFC 7675 §5.1).
  uint8_t r;
  platform::fill_random(&r, 1);
  int64_t next = config_.consent_interval_ms * (800 + int64_t(r) * 400 / 255) / 1000;
  consent_timer_ = loop_.add_timer(next < 1 ? 1 : next, [this] { consent_tick(); });
}

}  // namespace wr::ice
