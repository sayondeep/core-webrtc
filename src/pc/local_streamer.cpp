#include "pc/local_streamer.h"

#include <cstdio>
#include <optional>

#include "core/bytes.h"
#include "h264/nal.h"
#include "platform/platform.h"

namespace wr::pc {

sdp::MediaCapability camera_video_capability() {
  sdp::MediaCapability video;
  video.kind = "video";
  video.can_send = true;  // a camera: send only
  video.can_recv = false;

  // The one codec a Matter camera must have, in the flavour every browser
  // offers: Constrained Baseline (42e0), level 3.1 (1f), fragmentation allowed.
  sdp::Codec h264;
  h264.payload_type = 96;  // only used in our own offers; an answer reuses the offer's number
  h264.name = "H264";
  h264.clock_rate = 90000;
  h264.fmtp = "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f";
  // Feedback we act on, one line per kind (RFC 4585 §4.2), added step by step:
  //   nack pli   Step 33: picture lost -> a keyframe
  //   ccm fir    Step 33: full intra request (RFC 5104) -> a keyframe
  //   nack       Step 34: resend the lost packets the viewer names
  // The answer keeps only the lines both sides list (sdp/negotiate.cpp).
  h264.rtcp_fb = {"nack", "nack pli", "ccm fir"};
  video.codecs.push_back(h264);

  // Identity of the stream we will send: a random SSRC and a random CNAME.
  uint8_t r[12];
  platform::fill_random(r, sizeof r);
  video.ssrc = uint32_t(r[0]) << 24 | uint32_t(r[1]) << 16 | uint32_t(r[2]) << 8 | r[3];
  video.cname = to_hex(r + 4, 8);
  video.msid = "wr-stream wr-video";
  // Which stream this is and its limits (RFC 8851). Used in our offers.
  video.rids.push_back({"hi", true, "max-width=1920;max-height=1080;max-fps=30"});
  return video;
}

std::string h264_profile_level_id(const uint8_t* annex_b, size_t len) {
  // The SPS comes first in a stream; no need to walk megabytes for it.
  for (const h264::NalUnit& n : h264::split_annex_b(annex_b, len < 65536 ? len : 65536)) {
    if (n.type() != 7 || n.size < 4) continue;
    // Right after the NAL header byte: profile_idc, constraint flags, level_idc.
    char id[8];
    std::snprintf(id, sizeof id, "%02x%02x%02x", unsigned(n.data[1]), unsigned(n.data[2]), unsigned(n.data[3]));
    return id;
  }
  return "";
}

bool use_profile_level_of(sdp::MediaCapability& video, const uint8_t* annex_b, size_t len) {
  std::string id = h264_profile_level_id(annex_b, len);
  if (id.empty()) return false;
  for (sdp::Codec& c : video.codecs) {
    if (!c.is("H264")) continue;
    size_t at = c.fmtp.find("profile-level-id=");
    if (at == std::string::npos) c.fmtp += (c.fmtp.empty() ? "" : ";") + std::string("profile-level-id=") + id;
    else c.fmtp.replace(at + 17, 6, id);
  }
  return true;
}

// ---------------------------------------------------------------- sessions (Step 38)

// Every session sends its own stream: its own SSRC (RFC 3550: one per
// source, chosen at random) and CNAME (libwebrtc: one per PeerConnection).
static void fresh_identity(sdp::MediaCapability& m) {
  uint8_t r[12];
  platform::fill_random(r, sizeof r);
  m.ssrc = uint32_t(r[0]) << 24 | uint32_t(r[1]) << 16 | uint32_t(r[2]) << 8 | r[3];
  m.cname = to_hex(r + 4, 8);
}

LocalStreamer::~LocalStreamer() {
  // Nothing goes out from here: no messages, no callbacks, no logs. The
  // program's objects that would receive them may be gone already.
  destroying_ = true;
  if (reap_timer_) loop_.cancel_timer(reap_timer_);
  if (bitrate_timer_) loop_.cancel_timer(bitrate_timer_);
  std::vector<std::unique_ptr<Session>> all = std::move(graveyard_);
  for (auto& entry : sessions_) all.push_back(std::move(entry.second));
  sessions_.clear();
  for (auto& s : all) {
    s->removed_ = true;
    bury(std::move(s));
  }
}

const LocalStreamer::Session* LocalStreamer::session(SessionId id) const {
  auto it = sessions_.find(id);
  return it == sessions_.end() ? nullptr : it->second.get();
}

LocalStreamer::Session* LocalStreamer::find(SessionId id) {
  auto it = sessions_.find(id);
  return it == sessions_.end() ? nullptr : it->second.get();
}

std::vector<SessionId> LocalStreamer::session_ids() const {
  std::vector<SessionId> ids;
  for (const auto& entry : sessions_) ids.push_back(entry.first);
  return ids;
}

LocalStreamer::Session* LocalStreamer::admit(SessionId id) {
  // The same viewer starting over: its old attempt goes, quietly (it knows).
  if (Session* old = find(id)) remove(*old, EndReason::Replaced, false);
  if (sessions_.size() >= max_sessions_) {
    refused_++;
    log("session " + std::to_string(id) + " refused: already serving " + std::to_string(sessions_.size()) +
        " viewer(s), the most we take");
    Message bye;
    bye.type = MessageType::Bye;
    bye.session = id;
    bye.reason = EndReason::OutOfResources;
    if (on_message) on_message(bye);
    return nullptr;
  }
  // Step 19: one certificate for the device, made before the first call and
  // shared by every session after it. (On a microcontroller, making a key pair
  // for each call would only add delay to the call setup.)
  if (!config_.certificate) {
    std::string why;
    config_.certificate = dtls::Certificate::generate({}, &why);
    if (config_.certificate)
      log("dtls: certificate made in " + std::to_string(config_.certificate->generation_ms()) + " ms (ECDSA P-256, " +
          std::to_string(config_.certificate->der().size()) + " bytes), fingerprint sha-256 " +
          config_.certificate->fingerprint_text());
    else
      log("dtls: NO certificate: " + why);
  }
  std::unique_ptr<Session> owned(new Session(id));
  Session& s = *owned;
  s.config_ = config_;
  for (sdp::MediaCapability& m : s.config_.media)
    if (m.can_send) fresh_identity(m);
  // In the table BEFORE the first PeerConnection call: whatever runs from
  // inside it (a callback, a Bye) must find the session.
  sessions_[id] = std::move(owned);
  s.pc_ = std::make_unique<PeerConnection>(loop_, s.config_);  // one call = one PeerConnection
  hook_up(s);
  if (sessions_.size() > 1) log(s, "session begins: " + std::to_string(sessions_.size()) + " viewers now");
  // A session that never gets connected (the viewer vanished mid-setup, no
  // path at all) must not hold its slot for ever.
  if (setup_timeout_ms_ > 0) {
    Session* sp = &s;
    s.setup_timer_ = loop_.add_timer(setup_timeout_ms_, [this, sp] {
      sp->setup_timer_ = 0;
      if (sp->connected_ || sp->removed_) return;
      log(*sp, "not connected " + std::to_string(setup_timeout_ms_) + " ms after it began");
      remove(*sp, EndReason::SetupTimeout, true);
    });
  }
  return &s;
}

void LocalStreamer::hook_up(Session& s) {
  Session* sp = &s;  // stable: the Session lives in a unique_ptr
  PeerConnection& pc = *s.pc_;
  pc.on_log = [this, sp](const std::string& line) { log(*sp, line); };
  // Trickle ICE: each local candidate becomes a message the moment it is found.
  pc.on_ice_candidate = [this, sp](const IceCandidate& c) {
    Busy busy(*sp);
    Message m;
    m.type = MessageType::Candidate;
    m.candidate = c;
    send(*sp, m);
  };
  pc.on_ice_gathering_complete = [this, sp] {
    Busy busy(*sp);
    Message m;
    m.type = MessageType::EndOfCandidates;
    send(*sp, m);
  };
  // Step 32: the viewer's RTCP, decrypted, to this stream's reporter.
  pc.on_rtcp = [sp](const uint8_t* p, size_t n) {
    Busy busy(*sp);
    if (sp->rtcp_) sp->rtcp_->on_rtcp(p, n);
  };
  pc.on_ice_connection_state = [this, sp](ice::State st) {
    Busy busy(*sp);
    if (sp->removed_) return;
    if (st == ice::State::Connected) sp->had_ice_path_ = true;
    if (on_ice_connection_state) on_ice_connection_state(sp->id_, st);
  };
  pc.on_connection_state = [this, sp](ConnectionState st) {
    Busy busy(*sp);
    if (sp->removed_) return;  // our own close() while removing it
    on_state(*sp, st);
  };
}

void LocalStreamer::on_state(Session& s, ConnectionState st) {
  if (on_connection_state) on_connection_state(s.id_, st);  // the program hears it first
  if (s.removed_) return;
  switch (st) {
    case ConnectionState::Connected:
      // Step 31: media flows exactly while the connection is up. (Called from
      // inside the PeerConnection: attaching and detaching are fine here,
      // destroying the PeerConnection would not be.)
      s.connected_ = true;
      if (s.setup_timer_) loop_.cancel_timer(s.setup_timer_), s.setup_timer_ = 0;
      start_video(s);
      break;
    case ConnectionState::Failed: {
      stop_video(s);
      // Step 38: a failed session frees its slot — when it cannot come back.
      // DTLS refused, or ICE lost the path it had (consent): over. ICE that
      // never found a path may still find one (a late candidate revives the
      // checks), so that one waits for the setup deadline.
      const dtls::Transport* d = s.pc_->dtls();
      if ((d && d->state() == dtls::State::Failed) || s.had_ice_path_) remove(s, EndReason::Failed, true);
      else log(s, "no path yet: waiting for more candidates until the setup deadline");
      break;
    }
    case ConnectionState::Closed:
      // We never get here for our own close() (removed_ is set before it):
      // the viewer closed DTLS (close_notify). It hung up.
      remove(s, EndReason::Hangup, true);
      break;
    default:
      break;
  }
}

void LocalStreamer::send(Session& s, Message m) {
  if (s.removed_ || destroying_) return;
  m.session = s.id_;
  if (on_message) on_message(m);
}

// Take a session out. Safe from anywhere, including from inside its own
// PeerConnection's callbacks (then it is busy, and destroyed from the loop).
void LocalStreamer::remove(Session& s, EndReason reason, bool tell_viewer) {
  if (s.removed_) return;
  s.removed_ = true;  // first: from now on it sends nothing and ignores its callbacks
  const SessionId id = s.id_;
  if (s.setup_timer_) loop_.cancel_timer(s.setup_timer_), s.setup_timer_ = 0;
  stop_video(s);  // also fine inside a callback: the frame bus is not the PeerConnection
  log(s, std::string("session ends: ") + reason_name(reason));
  std::unique_ptr<Session> owned;
  auto it = sessions_.find(id);
  if (it != sessions_.end() && it->second.get() == &s) {
    owned = std::move(it->second);
    sessions_.erase(it);
  }
  if (owned && owned->busy_ > 0) {
    graveyard_.push_back(std::move(owned));
    if (!reap_timer_) reap_timer_ = loop_.add_timer(0, [this] {
      reap_timer_ = 0;
      reap();
    });
  } else if (owned) {
    bury(std::move(owned));
  }
  // LAST: these may run anything, also this streamer again (a signaling part
  // that answers at once). The session is out of the table already.
  if (on_session_ended) on_session_ended(id, reason);
  if (tell_viewer && !destroying_) {
    Message bye;
    bye.type = MessageType::Bye;
    bye.session = id;
    bye.reason = reason;
    if (on_message) on_message(bye);
  }
}

void LocalStreamer::bury(std::unique_ptr<Session> s) {
  if (s->setup_timer_) loop_.cancel_timer(s->setup_timer_), s->setup_timer_ = 0;
  stop_video(*s);  // before the PeerConnection it sends through goes away
  if (s->pc_) s->pc_->close();  // fires "closed": ignored, the session is removed
}  // destroyed here

void LocalStreamer::reap() {
  std::vector<std::unique_ptr<Session>> dead;
  dead.swap(graveyard_);
  for (auto& s : dead) bury(std::move(s));
}

void LocalStreamer::start_video(Session& s) {
  if (!video_bus_ || s.video_sender_ || !s.pc_) return;
  std::optional<SendParameters> p = s.pc_->send_parameters("video");
  if (!p) return log(s, "video: the negotiation left us nothing to send");
  if (p->codec != "H264") return log(s, "video: the answer chose " + p->codec + ", we only have H264");

  Session* sp = &s;  // stable: sessions live in unique_ptrs
  PeerConnection* pc = s.pc_.get();
  // Step 32: our RTCP for this stream. Its RTP clock is the sender's (the
  // same capture-time mapping as the packets' timestamps).
  rtp::RtcpReporter::Config rc;
  rc.ssrc = p->ssrc;
  rc.cname = p->cname;
  rc.interval_ms = rtcp_interval_ms_;
  s.rtcp_ = std::make_unique<rtp::RtcpReporter>(
      loop_, rc, [pc](const uint8_t* packet, size_t len) { return pc->send_rtcp(packet, len); },
      [sp](int64_t now_us) { return sp->video_sender_ ? sp->video_sender_->timestamp_for(now_us) : 0; });
  s.rtcp_->on_log = [this, sp](const std::string& line) { log(*sp, line); };
  rtp::RtcpReporter* rtcp = s.rtcp_.get();
  // Step 34: the packets we sent, encrypted, for resending after a NACK. At
  // most half the pacing rate may go to resends (loss often means congestion).
  if (retransmission_on_) {
    rtp::PacketHistory::Config hc;
    hc.max_resend_bps = pacing_.enabled ? pacing_.rate_bps / 2 : 0;
    s.history_ = std::make_unique<rtp::PacketHistory>(hc);
  }
  // Step 39: every viewer's pacer joins the streamer's one group.
  if (!pacer_group_) pacer_group_ = std::make_unique<rtp::PacerGroup>(loop_, pacing_);
  s.pacer_ = std::make_unique<rtp::Pacer>(
      *pacer_group_, [this, sp, pc, rtcp](const uint8_t* packet, size_t len, bool resend) -> rtp::Pacer::Outcome {
    // An original: encrypted here, as it leaves (so sequence numbers and SRTP
    // indexes stay in step), counted for our SR, kept for resending. A resend
    // comes from the history, encrypted already: sent as it is.
    //
    // Step 39: an original the link refused (busy) is encrypted ALREADY, and
    // SRTP must never protect one index twice (srtp/replay.h: ours refuses).
    // So its encrypted bytes wait in held_, and the pacer's retry of the same
    // packet sends exactly those. It is counted (SR, history) only once it
    // has really left.
    const uint8_t* out = packet;
    size_t out_len = len;
    const uint16_t seq = uint16_t(packet[2] << 8 | packet[3]);
    if (!resend) {
      if (sp->held_seq_ == int32_t(seq)) {
        out = sp->held_.data(), out_len = sp->held_.size();
      } else {
        sp->held_seq_ = -1;  // one held before never came back: the pacer dropped it (too old)
        const int64_t t0 = platform::now_us();
        if (!pc->protect_rtp(packet, len, sp->srtp_buf_)) return false;
        sp->srtp_us_ += uint64_t(platform::now_us() - t0), sp->srtp_packets_++;
        out = sp->srtp_buf_.data();
        out_len = sp->srtp_buf_.size();
      }
    }
    // The packet has left (or is lost on the way, which the viewer cannot
    // tell apart): our SR counts it, the history keeps it for a NACK.
    auto left = [&] {
      if (resend) return;
      rtcp->on_rtp_sent(packet, len);
      if (sp->history_) sp->history_->store(seq, out, out_len, EventLoop::now_ms());
      sp->held_seq_ = -1;
    };
    // Step 33: simulated network loss, for testing recovery: the packet
    // "leaves" (counted in our SR, as a real network loss would be) but never
    // arrives. At RANDOM, one in N on average: the first version dropped
    // exactly every Nth packet, and with N = 200 and a GOP of ~196 packets
    // (an 80-packet keyframe + 29 small P-frames) it hit EVERY keyframe in a
    // row — the picture never came back, and it looked like a Chrome bug.
    // xorshift32 from a fixed seed: the same losses on every run.
    uint32_t& rng = sp->drop_rng_;
    if (drop_one_in_ > 0) {
      rng ^= rng << 13, rng ^= rng >> 17, rng ^= rng << 5;
    }
    // (Resends can be lost too: then the viewer asks again after an RTT.)
    if (drop_one_in_ > 0 && rng % drop_one_in_ == 0) {
      sp->dropped_on_purpose_++, dropped_on_purpose_++;
      left();
      return true;
    }
    const int64_t t1 = platform::now_us();
    ice::SendResult r = pc->send_srtp_packet(out, out_len);
    sp->send_us_ += uint64_t(platform::now_us() - t1), sp->send_packets_++;
    if (r == ice::SendResult::Busy) {
      if (!resend && sp->held_seq_ != int32_t(seq)) {
        sp->held_.assign(out, out + out_len);
        sp->held_seq_ = seq;
      }
      return rtp::Pacer::Outcome::busy();  // the pacer keeps it and tries again next round
    }
    left();
    if (r == ice::SendResult::Ok && resend) sp->resends_sent_++;
    return r == ice::SendResult::Ok;
  });
  s.rtcp_->on_nack = [this, sp](const std::vector<uint16_t>& seqs) { nack(*sp, seqs); };

  // Step 33: keyframe requests (PLI, FIR, joining) go through the limiter to the bus.
  // Step 38: one encoder for every viewer: the keyframe one asks for, all get.
  s.keyframes_ = std::make_unique<rtp::KeyframeRequests>(loop_, rtp::KeyframeRequests::Config{},
                                                         [this] { video_bus_->request_keyframe(); });
  s.rtcp_->on_keyframe_request = [this, sp](const char* what) { keyframe_request(*sp, what); };
  rtp::VideoSender::Config vc;
  vc.payload_type = p->payload_type;
  vc.ssrc = p->ssrc;  // the receiver matches our packets to the m-line by it
  rtp::Pacer* pacer = s.pacer_.get();
  rtp::KeyframeRequests* keyframes = s.keyframes_.get();
  s.video_sender_ = std::make_unique<rtp::VideoSender>(
      vc, [pacer, keyframes](const uint8_t* packet, size_t len, const media::Frame& frame, bool last) {
        pacer->enqueue(packet, len);
        // Step 33: a keyframe is handed over; its last packet leaves once the
        // queue ahead of it has drained at the pacing rate.
        // (Step 39: in the shared group every viewer's queue counts.)
        if (last && frame.keyframe) keyframes->keyframe_sent(pacer->drain_ms());
      });
  update_pacing_rate();
  char line[240];
  std::snprintf(line, sizeof line,
                "video: sending mid %s, payload type %u (%s %s), SSRC %08x, paced at %.1f Mbit/s%s (shared by %zu viewer%s)",
                p->mid.c_str(), unsigned(p->payload_type), p->codec.c_str(), p->fmtp.c_str(), unsigned(p->ssrc),
                pacer_group_->rate() / 1e6, pacing_.enabled ? "" : " (pacing OFF)", pacer_group_->members(),
                pacer_group_->members() == 1 ? "" : "s");
  log(s, line);
  // Step 39b: the first viewer starts the bitrate controller's ticks.
  if (bitrate_ && !bitrate_timer_) bitrate_timer_ = loop_.add_timer(1000, [this] { bitrate_tick(); });
  video_bus_->attach(s.video_sender_.get());
  s.rtcp_->start();
  // The viewer can decode nothing before a keyframe. As the FIRST sink we
  // just started the source, and a source starts with one. Joining a stream
  // that already runs (other viewers, the recorder), we must ask for one —
  // asking always would make a file source skip ahead, and an encoder send
  // two keyframes in a row.
  if (video_bus_->sink_count() > 1) keyframe_request(s, "join");
}

// Step 34: the viewer is missing these packets. Each one that the history
// still has (and may resend) goes back into the pacer, ahead of new media.
void LocalStreamer::nack(Session& s, const std::vector<uint16_t>& seqs) {
  uint64_t& nack_messages_ = s.nack_messages_;
  nack_messages_++;
  if (!s.history_ || !s.pacer_) {
    if (nack_messages_ <= 3) log(s, "nack: " + std::to_string(seqs.size()) + " packets asked for -> ignored (resending switched off)");
    return;
  }
  const int64_t now = EventLoop::now_ms();
  const int64_t rtt_ms = s.rtcp_ && s.rtcp_->remote().rtt_us >= 0 ? s.rtcp_->remote().rtt_us / 1000 : -1;
  int resent = 0;
  std::string other;
  for (uint16_t seq : seqs) {
    const Bytes* packet = nullptr;
    rtp::PacketHistory::Verdict v = s.history_->request(seq, rtt_ms, now, &packet);
    if (v == rtp::PacketHistory::Verdict::Resend) {
      s.pacer_->enqueue(packet->data(), packet->size(), /*resend=*/true);
      resent++;
    } else if (other.size() < 120) {
      other += " " + std::to_string(seq) + ": " + rtp::PacketHistory::verdict_name(v) + ";";
    }
  }
  // The first ones, and any that could not be served, for learning; then quiet.
  if (nack_messages_ <= 5 || (!other.empty() && nack_messages_ <= 50)) {
    std::string first = std::to_string(seqs.front()) + (seqs.size() > 1 ? "..." + std::to_string(seqs.back()) : "");
    log(s, "nack: viewer misses " + std::to_string(seqs.size()) + " (" + first + ") -> " + std::to_string(resent) + " resent" +
        (rtt_ms >= 0 ? " (RTT " + std::to_string(rtt_ms) + " ms)" : "") + other);
  }
}

// Step 33: one request, through the limiter, logged with what became of it.
void LocalStreamer::keyframe_request(Session& s, const char* what) {
  if (!s.keyframes_) return;
  if (!keyframe_requests_on_) {
    log(s, std::string("keyframe: ") + what + " from the viewer -> ignored (keyframe requests switched off)");
    return;
  }
  int64_t rtt_ms = s.rtcp_ && s.rtcp_->remote().rtt_us >= 0 ? s.rtcp_->remote().rtt_us / 1000 : -1;
  rtp::KeyframeRequests::Outcome o = s.keyframes_->request(rtt_ms);
  // Every forwarded one; the others only at first (on a lossy link they come in dozens).
  if (o == rtp::KeyframeRequests::Outcome::Forwarded || s.keyframes_->counters().requests <= 10)
    log(s, std::string("keyframe: ") + what + (std::string(what) == "join" ? "" : " from the viewer") + " -> " +
        rtp::KeyframeRequests::outcome_name(o) +
        (rtt_ms >= 0 ? " (RTT " + std::to_string(rtt_ms) + " ms)" : ""));
}

void LocalStreamer::stop_video(Session& s) {
  if (!s.video_sender_) return;
  if (video_bus_) video_bus_->detach(s.video_sender_.get());
  char line[256];
  std::snprintf(line, sizeof line,
                "video: stopped after %llu frames, %llu packets (pacer: longest wait %lld ms, %llu dropped, "
                "link busy %llu times)",
                (unsigned long long)s.video_sender_->frames(), (unsigned long long)s.video_sender_->packets(),
                (long long)s.pacer_->max_wait_ms(), (unsigned long long)s.pacer_->dropped(),
                (unsigned long long)s.pacer_->busy());
  log(s, line);
  // Step 32: last words while the connection is still up (on failure or
  // close the send just fails): SR + SDES + BYE.
  if (s.keyframes_) {
    const rtp::KeyframeRequests::Counters& k = s.keyframes_->counters();
    std::snprintf(line, sizeof line,
                  "keyframe: %llu requests -> %llu passed on, %llu deferred, %llu already coming, %llu stale; "
                  "%llu keyframes sent (slowest answer %lld ms); %llu packets dropped on purpose",
                  (unsigned long long)k.requests, (unsigned long long)k.forwarded, (unsigned long long)k.deferred,
                  (unsigned long long)k.already_coming, (unsigned long long)k.stale, (unsigned long long)k.keyframes,
                  (long long)k.max_response_ms, (unsigned long long)s.dropped_on_purpose_);
    log(s, line);
  }
  if (s.history_) {
    const rtp::PacketHistory::Counters& h = s.history_->counters();
    std::snprintf(line, sizeof line,
                  "nack: %llu NACKs asked for %llu packets -> %llu resent (%llu sent), %llu not in the history, %llu too soon, "
                  "%llu over budget; history peak %zu packets, %zu kB",
                  (unsigned long long)s.nack_messages_, (unsigned long long)h.requested, (unsigned long long)h.resent,
                  (unsigned long long)s.resends_sent_, (unsigned long long)h.not_found, (unsigned long long)h.too_soon,
                  (unsigned long long)h.rate_limited, h.peak_packets, h.peak_bytes / 1024);
    log(s, line);
  }
  bool bye = s.rtcp_->send_bye();
  const rtp::RtcpReporter::Counters& rc = s.rtcp_->counters();
  std::snprintf(line, sizeof line, "rtcp: %llu reports sent (%llu SR), %llu received (%llu blocks about us), BYE %s",
                (unsigned long long)rc.sent, (unsigned long long)rc.sender_reports, (unsigned long long)rc.received,
                (unsigned long long)rc.report_blocks, bye ? "sent" : "not sent (no connection)");
  log(s, line);
  s.video_sender_.reset();
  s.pacer_.reset();  // leaves the group; its queued packets are dropped
  s.rtcp_.reset();   // after the pacer, which counts into it
  s.keyframes_.reset();
  s.history_.reset();  // after the pacer, which stores into it
  update_pacing_rate();  // Step 39: one viewer fewer shares the link
}

// Step 39: the shared pacer's rate. pacing_.rate_bps is the rate for ONE
// viewer: 2.5 x its bitrate (libwebrtc's pacing factor), room to smooth a
// keyframe. Each viewer adds a whole stream to the link, but not a whole
// pacing allowance: the sum of the streams needs headroom (resends, a
// keyframe in progress), not 2.5 x. So: at least the one-viewer rate, and
// at least 1.5 x the sum of the bitrates (= 0.6 x pacing_.rate_bps each).
//   viewers   1     2     3     4         (4 Mbit/s each, pacing_ 10 Mbit/s)
//   rate     10    12    18    24 Mbit/s  (separate pacers: 10, 20, 30, 40)
// A keyframe then reaches the second viewer later (they take turns), but
// the link to the Wi-Fi chip sees one paced stream instead of N bursts.
void LocalStreamer::update_pacing_rate() {
  if (!pacer_group_) return;
  // (Step 39b: NOT scaled down with the encoder's bitrate. The pacer must
  // never become the bottleneck: the encoder takes a moment to produce less,
  // and a slower pacer then queues more — see rtp/bitrate_controller.h.)
  const uint64_t one = pacing_.rate_bps;
  const uint64_t all = one * 6 / 10 * pacer_group_->members();
  pacer_group_->set_rate(uint32_t(all > one ? all : one));
}

// Step 39b: once a second: collect the signals, let the controller decide,
// and hand a new bitrate to the encoder (every viewer's: they share it).
void LocalStreamer::bitrate_tick() {
  bitrate_timer_ = 0;
  if (!bitrate_ || !pacer_group_ || pacer_group_->members() == 0) return;  // nobody watches: the next viewer restarts it
  rtp::BitrateController::Signals sig;
  // The worst viewer, from the reports that came since the last tick.
  for (auto& entry : sessions_) {
    const Session& s = *entry.second;
    if (!s.rtcp_) continue;
    const rtp::RtcpReporter::Remote& r = s.rtcp_->remote();
    if (r.valid && r.received_us > bitrate_last_us_ && r.fraction_lost > sig.worst_loss) sig.worst_loss = r.fraction_lost;
  }
  bitrate_last_us_ = platform::now_us();
  // Our own link: the queue now, and what the pacer had to drop since the last tick.
  sig.queue_ms = pacer_group_->oldest_wait_ms();
  const uint64_t drops = pacer_group_->dropped(), busy = pacer_group_->busy();
  sig.link_drops = drops - bitrate_last_drops_;
  sig.link_busy = busy - bitrate_last_busy_;
  bitrate_last_drops_ = drops, bitrate_last_busy_ = busy;

  const uint32_t before = bitrate_->bitrate();
  rtp::BitrateController::Decision d = bitrate_->update(EventLoop::now_ms(), sig);
  if (d.changed) {
    if (video_bus_) video_bus_->set_bitrate(d.bps);
    update_pacing_rate();
    char line[220];
    std::snprintf(line, sizeof line, "bitrate: %.2f -> %.2f Mbit/s: %s", before / 1e6, d.bps / 1e6, d.why.c_str());
    log(line);
  }
  bitrate_timer_ = loop_.add_timer(1000, [this] { bitrate_tick(); });
}

void LocalStreamer::send_offer(Session& s) {
  Busy busy(s);
  std::string error;
  auto offer = s.pc_->create_offer(&error);
  bool ok = offer && s.pc_->set_local_description(*offer, &error);
  if (s.removed_) return;
  if (!ok) {
    log(s, "cannot offer: " + error);
    return remove(s, EndReason::Failed, true);
  }
  Message m;
  m.type = MessageType::Offer;
  m.sdp = offer->sdp;
  // The offer goes out BEFORE any candidate: set_local_description started the
  // gathering, but candidates are reported from the event loop, never from inside it.
  send(s, m);
}

void LocalStreamer::call(SessionId session) {
  const int64_t t0 = platform::now_us();
  if (Session* s = admit(session)) send_offer(*s);
  const int64_t ms = (platform::now_us() - t0) / 1000;
  if (ms >= 10 && !destroying_) log("offer for session " + std::to_string(session) + " took " + std::to_string(ms) + " ms of the loop");
}

void LocalStreamer::handle(const Message& m) {
  // Step 38b: how long each message holds the loop (every other session's
  // video waits meanwhile). Logged when it is noticeable.
  const int64_t t0 = platform::now_us();
  handle_message(m);
  const int64_t ms = (platform::now_us() - t0) / 1000;
  if (ms >= 10 && !destroying_)
    log(std::string(type_name(m.type)) + " for session " + std::to_string(m.session) + " took " + std::to_string(ms) +
        " ms of the loop");
}

void LocalStreamer::handle_message(const Message& m) {
  std::string error;
  // For a message that needs a session that is not there.
  auto no_session = [&] {
    if (++unknown_session_logs_ <= 10)
      log(std::string(type_name(m.type)) + " for session " + std::to_string(m.session) + ", which does not exist: ignored");
  };
  switch (m.type) {
    case MessageType::Offer: {
      Session* s = admit(m.session);  // their offer replaces what this viewer had
      if (!s) return;
      Busy busy(*s);
      bool ok = s->pc_->set_remote_description({SdpType::Offer, m.sdp}, &error);
      if (s->removed_) return;
      if (!ok) {
        log(*s, "offer rejected: " + error);
        return remove(*s, EndReason::Failed, true);
      }
      auto answer = s->pc_->create_answer(&error);
      ok = answer && s->pc_->set_local_description(*answer, &error);
      if (s->removed_) return;
      if (!ok) {
        log(*s, "cannot answer: " + error);
        return remove(*s, EndReason::Failed, true);
      }
      Message out;
      out.type = MessageType::Answer;
      out.sdp = answer->sdp;
      send(*s, out);
      break;
    }
    case MessageType::RequestOffer:
      call(m.session);
      break;
    case MessageType::Answer: {
      Session* s = find(m.session);
      if (!s) return no_session();
      Busy busy(*s);
      bool ok = s->pc_->set_remote_description({SdpType::Answer, m.sdp}, &error);
      if (s->removed_) return;
      if (!ok) {
        log(*s, "answer rejected: " + error);
        return remove(*s, EndReason::Failed, true);
      }
      log(*s, "negotiation complete");
      break;
    }
    case MessageType::Candidate: {
      Session* s = find(m.session);
      if (!s) return no_session();
      Busy busy(*s);
      // Not an error for the session: e.g. a browser's mDNS candidate, which we
      // cannot use (its address shows up later as peer-reflexive).
      if (!s->pc_->add_ice_candidate(m.candidate, &error) && !s->removed_) log(*s, "remote candidate skipped: " + error);
      break;
    }
    case MessageType::EndOfCandidates:
      if (Session* s = find(m.session)) s->pc_->end_of_remote_candidates();
      break;
    case MessageType::Bye:
      // An unknown session: quiet (it ended already, from our side or theirs).
      if (Session* s = find(m.session)) remove(*s, m.reason, false);
      break;
    case MessageType::IceServers:
      // For the sessions that START after this; a running one keeps its own.
      config_.ice.stun_servers = m.stun_servers;
      config_.ice.policy = m.policy;
      log("ICE servers set: " + std::to_string(m.stun_servers.size()) + " STUN, policy " +
          (m.policy == ice::TransportPolicy::All ? "all" : "relay"));
      break;
    case MessageType::Ready:
    case MessageType::Hello:
      break;  // between the bridges (pc/bridge.h), never for us
  }
}

}  // namespace wr::pc
