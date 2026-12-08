#include "pc/peer_connection.h"

#include <algorithm>
#include <cstdio>

#include "ice/credentials.h"
#include "platform/platform.h"
#include "rtp/rtcp.h"

namespace wr::pc {

const char* state_name(SignalingState s) {
  switch (s) {
    case SignalingState::Stable: return "stable";
    case SignalingState::HaveLocalOffer: return "have-local-offer";
    case SignalingState::HaveRemoteOffer: return "have-remote-offer";
    case SignalingState::Closed: return "closed";
  }
  return "?";
}

const char* state_name(ConnectionState s) {
  switch (s) {
    case ConnectionState::New: return "new";
    case ConnectionState::Connecting: return "connecting";
    case ConnectionState::Connected: return "connected";
    case ConnectionState::Failed: return "failed";
    case ConnectionState::Closed: return "closed";
  }
  return "?";
}

static bool fail(std::string* error, const std::string& why) {
  if (error) *error = why;
  return false;
}

PeerConnection::PeerConnection(EventLoop& loop, Configuration config) : loop_(loop), config_(std::move(config)) {
  // One PeerConnection = one session = one set of ICE credentials (RFC 8445 §5.3).
  ice::Credentials cred = ice::random_credentials();
  local_params_.ice_ufrag = cred.ufrag;
  local_params_.ice_pwd = cred.pwd;
  // Step 19: the fingerprint of OUR certificate. The peer compares it with the
  // certificate we show in the DTLS handshake (Step 20).
  if (!config_.certificate) config_.certificate = dtls::Certificate::generate({}, &certificate_error_);
  if (config_.certificate) {
    const Sha256::Digest& d = config_.certificate->fingerprint();
    local_params_.fingerprint.algorithm = "sha-256";
    local_params_.fingerprint.digest.assign(d.begin(), d.end());
  }
  local_params_.media = config_.media;
}

PeerConnection::~PeerConnection() = default;

void PeerConnection::set_signaling_state(SignalingState s) {
  if (signaling_state_ == s) return;
  signaling_state_ = s;
  log(std::string("signalingState = ") + state_name(s));
  if (on_signaling_state) on_signaling_state(s);
}

void PeerConnection::close() {
  closed_ = true;
  // close_notify first, while the ICE path still exists to carry it.
  if (dtls_) dtls_->close();
  dtls_.reset();
  stop_srtp();
  agent_.reset();  // closes the candidate sockets, stops every timer
  update_connection_state();  // "closed", also when DTLS never started or had failed already
  set_signaling_state(SignalingState::Closed);
}

// ---------------------------------------------------------------- create

std::optional<SessionDescription> PeerConnection::create_offer(std::string* error) {
  if (signaling_state_ != SignalingState::Stable) {
    fail(error, std::string("create_offer in state ") + state_name(signaling_state_));
    return std::nullopt;
  }
  if (!config_.certificate) {
    fail(error, "no DTLS certificate: " + certificate_error_);
    return std::nullopt;
  }
  created_ = sdp::create_offer(local_params_);
  created_text_ = sdp::serialize(*created_);
  created_type_ = SdpType::Offer;
  return SessionDescription{SdpType::Offer, created_text_};
}

std::optional<SessionDescription> PeerConnection::create_answer(std::string* error) {
  if (signaling_state_ != SignalingState::HaveRemoteOffer || !remote_offer_) {
    fail(error, "create_answer without a remote offer");
    return std::nullopt;
  }
  if (!config_.certificate) {
    fail(error, "no DTLS certificate: " + certificate_error_);
    return std::nullopt;
  }
  std::string why;
  std::vector<std::string> notes;
  auto answer = sdp::create_answer(*remote_offer_, local_params_, &why, &notes);
  if (!answer) {
    fail(error, "cannot answer: " + why);
    return std::nullopt;
  }
  for (const std::string& n : notes) log(n);
  created_ = std::move(answer);
  created_text_ = sdp::serialize(*created_);
  created_type_ = SdpType::Answer;
  return SessionDescription{SdpType::Answer, created_text_};
}

// ---------------------------------------------------------------- set

bool PeerConnection::set_local_description(const SessionDescription& d, std::string* error) {
  // Browsers let a page edit the SDP between create and set ("SDP munging").
  // We do not: what we apply is exactly what we built.
  if (!created_ || d.type != created_type_ || d.sdp != created_text_)
    return fail(error, "set_local_description needs the description create_offer/create_answer just returned");

  if (d.type == SdpType::Offer) {
    if (signaling_state_ != SignalingState::Stable) return fail(error, "local offer in the wrong state");
    local_offer_ = *created_;
    local_ = *created_;
    we_answered_ = false;
    set_signaling_state(SignalingState::HaveLocalOffer);
    start_ice(*created_, ice::Role::Controlling);  // the offerer is the controlling agent (RFC 8445 §6.1.1)
  } else {
    if (signaling_state_ != SignalingState::HaveRemoteOffer) return fail(error, "local answer in the wrong state");
    remote_ = std::move(remote_offer_);
    remote_offer_.reset();
    local_ = *created_;
    we_answered_ = true;
    set_signaling_state(SignalingState::Stable);
    start_ice(*created_, ice::Role::Controlled);
    apply_remote_ice(*remote_);  // we have had the offer all along: checks can start at once
    // Our answer chose the DTLS role (RFC 8842 §5.3): "active" = we are the client.
    for (const sdp::Media& m : created_->media)
      if (!m.rejected()) {
        create_dtls(m.setup == sdp::Setup::Passive ? dtls::Role::Server : dtls::Role::Client, *remote_);
        break;
      }
  }
  created_.reset();
  return true;
}

bool PeerConnection::set_remote_description(const SessionDescription& d, std::string* error) {
  std::string why;
  auto session = sdp::parse(d.sdp, &why);  // untrusted input: parse() bounds everything
  if (!session) return fail(error, "invalid SDP: " + why);

  if (d.type == SdpType::Offer) {
    // An offer while ours is out ("glare") would need a rollback; not supported.
    if (signaling_state_ != SignalingState::Stable) return fail(error, "remote offer in the wrong state");
    remote_offer_ = std::move(session);
    set_signaling_state(SignalingState::HaveRemoteOffer);
    return true;
  }

  if (signaling_state_ != SignalingState::HaveLocalOffer || !local_offer_)
    return fail(error, "remote answer, but we have no offer out");
  std::vector<std::string> notes;
  if (!sdp::check_answer(*local_offer_, *session, &why, &notes)) return fail(error, "answer does not fit our offer: " + why);
  for (const std::string& n : notes) log(n);
  remote_ = std::move(session);
  local_offer_.reset();
  set_signaling_state(SignalingState::Stable);
  // The peer's checks may have arrived BEFORE this answer (they need only our
  // password, which was in our offer) and were answered already. Only now do
  // we know ITS password and can send our own.
  apply_remote_ice(*remote_);
  // We offered "actpass"; the answer decided: it is "active" (it starts the
  // handshake, we are the server) or "passive" (we start, we are the client).
  for (const sdp::Media& m : remote_->media)
    if (!m.rejected()) {
      create_dtls(m.setup == sdp::Setup::Active ? dtls::Role::Server : dtls::Role::Client, *remote_);
      break;
    }
  return true;
}

// ---------------------------------------------------------------- ICE

void PeerConnection::start_ice(const sdp::Session& local, ice::Role role) {
  ice::Agent::Config cfg;
  cfg.local = {local_params_.ice_ufrag, local_params_.ice_pwd};
  cfg.role = role;
  cfg.gather = config_.ice;
  cfg.consent_interval_ms = config_.consent_interval_ms;
  cfg.consent_timeout_ms = config_.consent_timeout_ms;
  // With BUNDLE every media section shares one transport, so every candidate
  // belongs to ONE section: the bundle's tagged one, the first mid of
  // a=group:BUNDLE (RFC 9143 §7.2) — failing that the first section in use.
  // Not simply media[0]: when we reject the first section (a controller
  // offering audio before video, and we had no audio), media[0] has port 0,
  // and the candidates named a section that does not exist on the wire.
  // libwebrtc let it pass through BUNDLE; a stricter peer need not.
  std::string mid = "0";
  int mline = 0;
  for (size_t i = 0; i < local.media.size(); i++) {
    const sdp::Media& m = local.media[i];
    const bool tagged = !local.bundle.empty() && m.mid == local.bundle.front();
    const bool first_in_use = local.bundle.empty() && !m.rejected();
    if (tagged || first_in_use) {
      mid = m.mid;
      mline = int(i);
      break;
    }
  }

  agent_ = std::make_unique<ice::Agent>(loop_, cfg);
  agent_->on_log = [this](const std::string& s) { log("ice: " + s); };
  agent_->on_candidate = [this, mid, mline](const ice::Candidate& c) {
    if (on_ice_candidate) on_ice_candidate(IceCandidate{c.to_sdp(), mid, mline, local_params_.ice_ufrag});
  };
  agent_->on_gathering_done = [this] {
    if (on_ice_gathering_complete) on_ice_gathering_complete();
  };
  agent_->on_state = [this](ice::State s) {
    if (on_ice_connection_state) on_ice_connection_state(s);
    update_connection_state();
  };
  // Step 20: the moment there is a pair to send on, DTLS can begin.
  agent_->on_selected = [this](const ice::Agent::Pair&) { start_dtls(); };
  // Step 18: everything that is not STUN comes up here, already checked to be
  // from the peer. Each kind gets its own consumer in the steps named below.
  agent_->on_data = [this](ice::PacketKind kind, const uint8_t* data, size_t len) {
    on_transport_data(kind, data, len);
  };
  agent_->start();

  // Remote candidates that were trickled before we had an agent.
  for (const ice::Candidate& c : early_candidates_) agent_->add_remote_candidate(c);
  early_candidates_.clear();
}

void PeerConnection::apply_remote_ice(const sdp::Session& remote) {
  if (!agent_) return;
  // With BUNDLE the ICE parameters are the same in every media section; take
  // the first section that is in use.
  bool have_credentials = false;
  for (const sdp::Media& m : remote.media) {
    if (m.rejected() || m.ice_ufrag.empty()) continue;
    agent_->set_remote_credentials(m.ice_ufrag, m.ice_pwd);
    log("ice: remote ufrag " + m.ice_ufrag + ", checks can be sent now");
    have_credentials = true;
    break;
  }
  if (!have_credentials) {
    log("ice: the remote description has no usable ICE credentials");
    return;
  }
  // Candidates INSIDE the description (RFC 8839 §5.1: "a=candidate" in the
  // media sections). A browser trickles them one by one later; a peer that
  // gathers first and sends one complete offer — some Matter controllers
  // (SmartThings: no ProvideICECandidates ever came) — puts them all here.
  // Before, these lines were kept as plain attributes and never reached the
  // agent: the camera had no address to check, the controller waited for
  // ours, and the call ended after ~13 s. With BUNDLE every section names
  // the same transport, so the same candidate may appear in each: added once.
  std::vector<std::string> seen;
  for (const sdp::Media& m : remote.media) {
    if (m.rejected()) continue;
    for (const sdp::Attribute& a : m.attributes) {
      if (a.name != "candidate") continue;
      if (std::find(seen.begin(), seen.end(), a.value) != seen.end()) continue;
      seen.push_back(a.value);
      std::string why;
      auto cand = ice::parse_candidate("candidate:" + a.value, &why);
      if (!cand) {
        log("ice: candidate in the remote description unreadable: " + why);
        continue;
      }
      if (agent_->add_remote_candidate(*cand, &why))
        log("ice: candidate in the remote description: " + cand->to_string());
      else
        log("ice: candidate in the remote description not usable: " + cand->to_string() + ": " + why);
    }
  }
}

void PeerConnection::on_transport_data(ice::PacketKind kind, const uint8_t* data, size_t len) {
  switch (kind) {
    case ice::PacketKind::Dtls:
      if (dtls_) {
        // Step 38b: a handshake flight is elliptic-curve work (ECDHE, ECDSA)
        // on the loop: say when it blocks it noticeably.
        const int64_t t0 = platform::now_us();
        dtls_->receive(data, len);
        const int64_t ms = (platform::now_us() - t0) / 1000;
        if (ms >= 10 && dtls_) log("dtls: one datagram took " + std::to_string(ms) + " ms of the loop");
      } else if (early_dtls_.size() < dtls::Transport::kMaxEarlyDatagrams) {
        // We offered and the answer has not arrived, but the peer's ICE check
        // succeeded and it started DTLS already. RFC 8842 §5.2: be prepared for
        // that. We keep its ClientHello until the answer tells us the fingerprint.
        if (early_dtls_.empty()) log("dtls: the peer started the handshake before its answer arrived: kept for later");
        early_dtls_.emplace_back(data, data + len);
      }
      break;
    case ice::PacketKind::Rtp:  // SRTP -> RTP (audio from the viewer, Step 43)
      receive_srtp(false, data, len);
      break;
    case ice::PacketKind::Rtcp:  // SRTCP -> RTCP (reports: Step 32; PLI, NACK: Steps 33-34)
      receive_srtp(true, data, len);
      break;
    case ice::PacketKind::Stun:     // never delivered: the agent keeps STUN
    case ice::PacketKind::Unknown:  // never delivered: dropped at the door
      break;
  }
}

// ---------------------------------------------------------------- DTLS (Step 20)

void PeerConnection::create_dtls(dtls::Role role, const sdp::Session& remote) {
  if (dtls_ || !agent_) return;
  // The peer's fingerprint: the same in every media section with BUNDLE.
  const sdp::Fingerprint* fp = nullptr;
  for (const sdp::Media& m : remote.media)
    if (!m.rejected() && m.fingerprint.present()) {
      fp = &m.fingerprint;
      break;
    }
  dtls::Transport::Config cfg;
  cfg.role = role;
  cfg.certificate = config_.certificate;
  bool sha256 = fp && fp->digest.size() == Sha256::kDigestSize && fp->algorithm == "sha-256";  // parser: lower case
  if (sha256) std::copy(fp->digest.begin(), fp->digest.end(), cfg.remote_fingerprint.begin());

  dtls_ = std::make_unique<dtls::Transport>(loop_, cfg);
  dtls_->on_log = [this](const std::string& s) { log(s); };
  // Out through the ICE agent: the selected pair, and only with consent (Step 18).
  dtls_->send_packet = [this](const uint8_t* d, size_t n) { return agent_ && agent_->send(d, n) == ice::SendResult::Ok; };
  dtls_->on_state = [this](dtls::State s) {
    // Step 22: the keys first, so media can flow the moment we say "connected".
    if (s == dtls::State::Connected) start_srtp();
    if (s == dtls::State::Failed || s == dtls::State::Closed) stop_srtp();
    if (on_dtls_state) on_dtls_state(s);
    update_connection_state();
  };
  log(std::string("dtls: we are the ") + dtls::role_name(role) +
      (role == dtls::Role::Client ? " (we send the ClientHello once ICE has a pair)" : " (the peer sends the ClientHello)"));
  if (!sha256) {
    // Only sha-256 is in use by browsers today; anything else we cannot check.
    log("dtls: the remote description has no sha-256 fingerprint; cannot verify the peer");
    dtls_->on_state = nullptr;
    dtls_.reset();
    dtls_unverifiable_ = true;  // remembered: later ICE changes must not turn "failed" back into "connecting"
    update_connection_state();
    return;
  }
  for (const Bytes& d : early_dtls_) dtls_->receive(d.data(), d.size());
  early_dtls_.clear();
  start_dtls();  // if ICE has selected a pair already
}

void PeerConnection::start_dtls() {
  if (!dtls_ || !agent_ || dtls_->state() != dtls::State::New) return;
  const ice::Agent::Pair* pair = agent_->selected();
  if (!pair) return;  // later: on_selected calls us
  // The server binds its cookie to the client's address: the far end of the pair.
  dtls_->start(agent_->remote_candidates()[pair->remote].addr.to_string());
}

void PeerConnection::update_connection_state() {
  ice::State ice = agent_ ? agent_->state() : ice::State::New;
  dtls::State d = dtls_ ? dtls_->state() : (dtls_unverifiable_ ? dtls::State::Failed : dtls::State::New);
  ConnectionState s;
  if (closed_ || d == dtls::State::Closed) s = ConnectionState::Closed;
  else if (ice == ice::State::Failed || d == dtls::State::Failed) s = ConnectionState::Failed;
  else if (ice == ice::State::Connected && d == dtls::State::Connected) s = ConnectionState::Connected;
  else if (ice != ice::State::New || d != dtls::State::New) s = ConnectionState::Connecting;
  else s = ConnectionState::New;
  if (s == connection_state_) return;
  connection_state_ = s;
  log(std::string("connectionState = ") + state_name(s));
  if (on_connection_state) on_connection_state(s);
}

// ---------------------------------------------------------------- SRTP (Step 22)

// (What the log says about an RTCP packet comes from rtp::rtcp::describe, Step 32.)

void PeerConnection::start_srtp() {
  if (!dtls_ || srtp_out_.ready()) return;
  const dtls::SrtpKeys& k = dtls_->srtp_keys();
  if (k.empty()) {
    log("srtp: DTLS agreed on no SRTP profile: no media possible");
    return;
  }
  const dtls::SrtpKeys::Direction& out = dtls_->srtp_outgoing();
  const dtls::SrtpKeys::Direction& in = dtls_->srtp_incoming();
  std::string why;
  if (!srtp_out_.set_keys(k.profile, out.key.data(), out.key.size(), out.salt.data(), out.salt.size(), &why) ||
      !srtp_in_.set_keys(k.profile, in.key.data(), in.key.size(), in.salt.data(), in.salt.size(), &why)) {
    log("srtp: cannot use the keys: " + why);
    stop_srtp();
    return;
  }
  const bool client = dtls_->role() == dtls::Role::Client;
  log(std::string("srtp: session keys made (RFC 3711 §4.3): we send with the ") + (client ? "client" : "server") +
      " master key, receive with the " + (client ? "server" : "client") +
      " one; 3 keys for RTP + 3 for RTCP per direction");
}

void PeerConnection::stop_srtp() {
  srtp_out_.clear();
  srtp_in_.clear();
}

void PeerConnection::receive_srtp(bool rtcp, const uint8_t* data, size_t len) {
  if (!srtp_in_.ready()) {
    // Possible: the peer finished the handshake (its last flight) and sent
    // media before its Finished reached us, or after a failure.
    srtp_stats_.before_keys++;
    return;
  }
  srtp_rx_buf_.assign(data, data + len);  // unprotect works in place; the agent's buffer is not ours
  srtp::PacketInfo info;
  size_t n = len;
  srtp::Status st = rtcp ? srtp_in_.unprotect_rtcp(srtp_rx_buf_.data(), n, &info)
                         : srtp_in_.unprotect_rtp(srtp_rx_buf_.data(), n, &info);
  if (st != srtp::Status::Ok) {
    srtp_stats_.rejected++;
    // The first refusal of each kind, then quiet: a flood must not flood the log.
    uint16_t bit = uint16_t(1u << int(st));
    if (!(srtp_rx_refusals_logged_ & bit)) {
      srtp_rx_refusals_logged_ |= bit;
      log(std::string(rtcp ? "srtcp" : "srtp") + ": dropped a " + std::to_string(len) + "-byte packet: " +
          srtp::status_name(st) + " (only the first of this kind is logged)");
    }
    return;
  }
  if (rtcp) {
    srtp_stats_.rtcp_in++;
    if (srtp_stats_.rtcp_in <= 3) {
      // Say exactly what happened: only bytes after the first 8 are encrypted,
      // and E = 0 means the sender did not encrypt at all (RFC 3711 allows it).
      const char* what = !info.encrypted ? "authenticated (E=0: sent unencrypted)"
                         : n > 8         ? "authenticated and decrypted"
                                         : "authenticated (nothing to decrypt: all 8 bytes are header)";
      char head[160];
      std::snprintf(head, sizeof head, "srtcp: packet %llu %s (%zu -> %zu bytes, index %llu): ",
                    (unsigned long long)srtp_stats_.rtcp_in, what, len, n, (unsigned long long)info.index);
      log(head + rtp::rtcp::describe(srtp_rx_buf_.data(), n) + (srtp_stats_.rtcp_in == 3 ? "; the rest quietly" : ""));
    }
    if (on_rtcp) on_rtcp(srtp_rx_buf_.data(), n);
  } else {
    srtp_stats_.rtp_in++;
    if (!srtp_first_rtp_logged_) {
      srtp_first_rtp_logged_ = true;
      char head[128];
      std::snprintf(head, sizeof head, "srtp: first RTP packet authenticated and decrypted: SSRC 0x%08x, index %llu, %zu -> %zu bytes",
                    unsigned(info.ssrc), (unsigned long long)info.index, len, n);
      log(head);
    }
    if (on_rtp) on_rtp(srtp_rx_buf_.data(), n);
  }
}

bool PeerConnection::send_srtp(bool rtcp, const uint8_t* packet, size_t len) {
  if (!srtp_out_.ready() || !agent_) return false;
  srtp_tx_buf_.resize(len + srtp::kRtcpOverhead);  // room for either trailer
  std::copy(packet, packet + len, srtp_tx_buf_.begin());
  size_t n = len;
  srtp::Status st = rtcp ? srtp_out_.protect_rtcp(srtp_tx_buf_.data(), n, srtp_tx_buf_.size())
                         : srtp_out_.protect_rtp(srtp_tx_buf_.data(), n, srtp_tx_buf_.size());
  if (st != srtp::Status::Ok) {
    uint16_t bit = uint16_t(1u << int(st));
    if (!(srtp_tx_refusals_logged_ & bit)) {
      srtp_tx_refusals_logged_ |= bit;
      log(std::string(rtcp ? "srtcp" : "srtp") + ": not sent: " + srtp::status_name(st));
    }
    return false;
  }
  if (agent_->send(srtp_tx_buf_.data(), n) != ice::SendResult::Ok) return false;
  (rtcp ? srtp_stats_.rtcp_out : srtp_stats_.rtp_out)++;
  return true;
}

bool PeerConnection::send_rtp(const uint8_t* packet, size_t len) { return send_srtp(false, packet, len); }

bool PeerConnection::protect_rtp(const uint8_t* packet, size_t len, Bytes& out) {
  if (!srtp_out_.ready()) return false;
  out.resize(len + srtp::kRtpOverhead);
  std::copy(packet, packet + len, out.begin());
  size_t n = len;
  srtp::Status st = srtp_out_.protect_rtp(out.data(), n, out.size());
  if (st != srtp::Status::Ok) {
    uint16_t bit = uint16_t(1u << int(st));
    if (!(srtp_tx_refusals_logged_ & bit)) {
      srtp_tx_refusals_logged_ |= bit;
      log(std::string("srtp: not sent: ") + srtp::status_name(st));
    }
    return false;
  }
  out.resize(n);
  return true;
}

ice::SendResult PeerConnection::send_srtp_packet(const uint8_t* packet, size_t len) {
  if (!srtp_out_.ready() || !agent_) return ice::SendResult::NoPair;  // keys gone: the session is over
  ice::SendResult r = agent_->send(packet, len);
  if (r == ice::SendResult::Ok) srtp_stats_.rtp_out++;
  return r;
}
bool PeerConnection::send_rtcp(const uint8_t* packet, size_t len) { return send_srtp(true, packet, len); }

bool PeerConnection::add_ice_candidate(const IceCandidate& c, std::string* error) {
  if (!remote_ && !remote_offer_) return fail(error, "candidate before the remote description");
  std::string why;
  auto cand = ice::parse_candidate(c.candidate, &why);
  if (!cand) return fail(error, "unreadable candidate: " + why);
  if (!agent_) {
    if (early_candidates_.size() < ice::Agent::kMaxRemoteCandidates) early_candidates_.push_back(*cand);
    return true;
  }
  if (!agent_->add_remote_candidate(*cand, &why)) return fail(error, cand->to_string() + " not usable: " + why);
  return true;
}

std::optional<SendParameters> PeerConnection::send_parameters(const std::string& kind) const {
  // Complete = stable, with both descriptions. The ANSWER holds the outcome:
  // the codecs it kept (in the offerer's numbering) and the directions agreed.
  if (signaling_state_ != SignalingState::Stable || !local_ || !remote_) return std::nullopt;
  const sdp::Session& answer = we_answered_ ? *local_ : *remote_;
  for (size_t i = 0; i < answer.media.size() && i < local_->media.size(); i++) {
    const sdp::Media& a = answer.media[i];
    const sdp::Media& ours = local_->media[i];
    if (a.kind != kind || a.rejected() || a.codecs.empty()) continue;
    // Is sending ours to do? Our own m-line must say send or sendrecv.
    if (ours.direction != sdp::Direction::SendOnly && ours.direction != sdp::Direction::SendRecv) continue;
    if (ours.ssrcs.empty()) continue;
    SendParameters p;
    p.mid = a.mid;
    p.payload_type = uint8_t(a.codecs.front().payload_type);  // the first = the one to use
    p.codec = a.codecs.front().name;
    p.fmtp = a.codecs.front().fmtp;
    p.ssrc = ours.ssrcs.front().id;
    p.cname = ours.ssrcs.front().cname;
    return p;
  }
  return std::nullopt;
}

}  // namespace wr::pc
