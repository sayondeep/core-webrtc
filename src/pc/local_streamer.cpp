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

LocalStreamer::~LocalStreamer() { stop_video(); }

void LocalStreamer::start_video() {
  if (!video_bus_ || video_sender_ || !pc_) return;
  std::optional<SendParameters> p = pc_->send_parameters("video");
  if (!p) return log("video: the negotiation left us nothing to send");
  if (p->codec != "H264") return log("video: the answer chose " + p->codec + ", we only have H264");

  PeerConnection* pc = pc_.get();
  // Step 32: our RTCP for this stream. Its RTP clock is the sender's (the
  // same capture-time mapping as the packets' timestamps).
  rtp::RtcpReporter::Config rc;
  rc.ssrc = p->ssrc;
  rc.cname = p->cname;
  rc.interval_ms = rtcp_interval_ms_;
  rtcp_ = std::make_unique<rtp::RtcpReporter>(
      loop_, rc, [pc](const uint8_t* packet, size_t len) { return pc->send_rtcp(packet, len); },
      [this](int64_t now_us) { return video_sender_ ? video_sender_->timestamp_for(now_us) : 0; });
  rtcp_->on_log = [this](const std::string& s) { log(s); };
  rtp::RtcpReporter* rtcp = rtcp_.get();
  // Step 34: the packets we sent, encrypted, for resending after a NACK. At
  // most half the pacing rate may go to resends (loss often means congestion).
  if (retransmission_on_) {
    rtp::PacketHistory::Config hc;
    hc.max_resend_bps = pacing_.enabled ? pacing_.rate_bps / 2 : 0;
    history_ = std::make_unique<rtp::PacketHistory>(hc);
  }
  pacer_ = std::make_unique<rtp::Pacer>(loop_, pacing_, [this, pc, rtcp](const uint8_t* packet, size_t len, bool resend) {
    // An original: encrypted here, as it leaves (so sequence numbers and SRTP
    // indexes stay in step), counted for our SR, kept for resending. A resend
    // comes from the history, encrypted already: sent as it is.
    const uint8_t* out = packet;
    size_t out_len = len;
    if (!resend) {
      const int64_t t0 = platform::now_us();
      if (!pc->protect_rtp(packet, len, srtp_buf_)) return false;
      srtp_us_ += uint64_t(platform::now_us() - t0), srtp_packets_++;
      rtcp->on_rtp_sent(packet, len);
      if (history_) history_->store(uint16_t(packet[2] << 8 | packet[3]), srtp_buf_.data(), srtp_buf_.size(), EventLoop::now_ms());
      out = srtp_buf_.data();
      out_len = srtp_buf_.size();
    }
    // Step 33: simulated network loss, for testing recovery: the packet
    // "leaves" (counted in our SR, as a real network loss would be) but never
    // arrives. At RANDOM, one in N on average: the first version dropped
    // exactly every Nth packet, and with N = 200 and a GOP of ~196 packets
    // (an 80-packet keyframe + 29 small P-frames) it hit EVERY keyframe in a
    // row — the picture never came back, and it looked like a Chrome bug.
    // xorshift32 from a fixed seed: the same losses on every run.
    if (drop_one_in_ > 0) {
      drop_rng_ ^= drop_rng_ << 13, drop_rng_ ^= drop_rng_ >> 17, drop_rng_ ^= drop_rng_ << 5;
    }
    // (Resends can be lost too: then the viewer asks again after an RTT.)
    if (drop_one_in_ > 0 && drop_rng_ % drop_one_in_ == 0) {
      dropped_on_purpose_++;
      return true;
    }
    bool ok = pc->send_srtp_packet(out, out_len);
    if (ok && resend) resends_sent_++;
    return ok;
  });
  rtcp_->on_nack = [this](const std::vector<uint16_t>& seqs) { nack(seqs); };

  // Step 33: keyframe requests (PLI, FIR, joining) go through the limiter to the bus.
  keyframes_ = std::make_unique<rtp::KeyframeRequests>(loop_, rtp::KeyframeRequests::Config{},
                                                       [this] { video_bus_->request_keyframe(); });
  rtcp_->on_keyframe_request = [this](const char* what) { keyframe_request(what); };
  rtp::VideoSender::Config vc;
  vc.payload_type = p->payload_type;
  vc.ssrc = p->ssrc;  // the receiver matches our packets to the m-line by it
  rtp::Pacer* pacer = pacer_.get();
  rtp::KeyframeRequests* keyframes = keyframes_.get();
  video_sender_ = std::make_unique<rtp::VideoSender>(
      vc, [pacer, keyframes](const uint8_t* packet, size_t len, const media::Frame& frame, bool last) {
        pacer->enqueue(packet, len);
        // Step 33: a keyframe is handed over; its last packet leaves once the
        // queue ahead of it has drained at the pacing rate.
        if (last && frame.keyframe) {
          int64_t ms = pacer->rate() > 0 ? int64_t(pacer->queued_bytes() * 8000 / pacer->rate()) : 0;
          keyframes->keyframe_sent(ms);
        }
      });
  char line[200];
  std::snprintf(line, sizeof line, "video: sending mid %s, payload type %u (%s %s), SSRC %08x, paced at %.1f Mbit/s%s",
                p->mid.c_str(), unsigned(p->payload_type), p->codec.c_str(), p->fmtp.c_str(), unsigned(p->ssrc),
                pacing_.rate_bps / 1e6, pacing_.enabled ? "" : " (pacing OFF)");
  log(line);
  video_bus_->attach(video_sender_.get());
  rtcp_->start();
  // The viewer can decode nothing before a keyframe. As the FIRST sink we
  // just started the source, and a source starts with one. Joining a stream
  // that already runs (other viewers, the recorder), we must ask for one —
  // asking always would make a file source skip ahead, and an encoder send
  // two keyframes in a row.
  if (video_bus_->sink_count() > 1) keyframe_request("join");
}

// Step 34: the viewer is missing these packets. Each one that the history
// still has (and may resend) goes back into the pacer, ahead of new media.
void LocalStreamer::nack(const std::vector<uint16_t>& seqs) {
  nack_messages_++;
  if (!history_ || !pacer_) {
    if (nack_messages_ <= 3) log("nack: " + std::to_string(seqs.size()) + " packets asked for -> ignored (resending switched off)");
    return;
  }
  const int64_t now = EventLoop::now_ms();
  const int64_t rtt_ms = rtcp_ && rtcp_->remote().rtt_us >= 0 ? rtcp_->remote().rtt_us / 1000 : -1;
  int resent = 0;
  std::string other;
  for (uint16_t seq : seqs) {
    const Bytes* packet = nullptr;
    rtp::PacketHistory::Verdict v = history_->request(seq, rtt_ms, now, &packet);
    if (v == rtp::PacketHistory::Verdict::Resend) {
      pacer_->enqueue(packet->data(), packet->size(), /*resend=*/true);
      resent++;
    } else if (other.size() < 120) {
      other += " " + std::to_string(seq) + ": " + rtp::PacketHistory::verdict_name(v) + ";";
    }
  }
  // The first ones, and any that could not be served, for learning; then quiet.
  if (nack_messages_ <= 5 || (!other.empty() && nack_messages_ <= 50)) {
    std::string first = std::to_string(seqs.front()) + (seqs.size() > 1 ? "..." + std::to_string(seqs.back()) : "");
    log("nack: viewer misses " + std::to_string(seqs.size()) + " (" + first + ") -> " + std::to_string(resent) + " resent" +
        (rtt_ms >= 0 ? " (RTT " + std::to_string(rtt_ms) + " ms)" : "") + other);
  }
}

// Step 33: one request, through the limiter, logged with what became of it.
void LocalStreamer::keyframe_request(const char* what) {
  if (!keyframes_) return;
  if (!keyframe_requests_on_) {
    log(std::string("keyframe: ") + what + " from the viewer -> ignored (keyframe requests switched off)");
    return;
  }
  int64_t rtt_ms = rtcp_ && rtcp_->remote().rtt_us >= 0 ? rtcp_->remote().rtt_us / 1000 : -1;
  rtp::KeyframeRequests::Outcome o = keyframes_->request(rtt_ms);
  // Every forwarded one; the others only at first (on a lossy link they come in dozens).
  if (o == rtp::KeyframeRequests::Outcome::Forwarded || keyframes_->counters().requests <= 10)
    log(std::string("keyframe: ") + what + (std::string(what) == "join" ? "" : " from the viewer") + " -> " +
        rtp::KeyframeRequests::outcome_name(o) +
        (rtt_ms >= 0 ? " (RTT " + std::to_string(rtt_ms) + " ms)" : ""));
}

void LocalStreamer::stop_video() {
  if (!video_sender_) return;
  if (video_bus_) video_bus_->detach(video_sender_.get());
  char line[256];
  std::snprintf(line, sizeof line, "video: stopped after %llu frames, %llu packets (pacer: longest wait %lld ms, %llu dropped)",
                (unsigned long long)video_sender_->frames(), (unsigned long long)video_sender_->packets(),
                (long long)pacer_->max_wait_ms(), (unsigned long long)pacer_->dropped());
  log(line);
  // Step 32: last words while the connection is still up (on failure or
  // close the send just fails): SR + SDES + BYE.
  if (keyframes_) {
    const rtp::KeyframeRequests::Counters& k = keyframes_->counters();
    std::snprintf(line, sizeof line,
                  "keyframe: %llu requests -> %llu passed on, %llu deferred, %llu already coming, %llu stale; "
                  "%llu keyframes sent (slowest answer %lld ms); %llu packets dropped on purpose",
                  (unsigned long long)k.requests, (unsigned long long)k.forwarded, (unsigned long long)k.deferred,
                  (unsigned long long)k.already_coming, (unsigned long long)k.stale, (unsigned long long)k.keyframes,
                  (long long)k.max_response_ms, (unsigned long long)dropped_on_purpose_);
    log(line);
  }
  if (history_) {
    const rtp::PacketHistory::Counters& h = history_->counters();
    std::snprintf(line, sizeof line,
                  "nack: %llu NACKs asked for %llu packets -> %llu resent (%llu sent), %llu not in the history, %llu too soon, "
                  "%llu over budget; history peak %zu packets, %zu kB",
                  (unsigned long long)nack_messages_, (unsigned long long)h.requested, (unsigned long long)h.resent,
                  (unsigned long long)resends_sent_, (unsigned long long)h.not_found, (unsigned long long)h.too_soon,
                  (unsigned long long)h.rate_limited, h.peak_packets, h.peak_bytes / 1024);
    log(line);
  }
  bool bye = rtcp_->send_bye();
  const rtp::RtcpReporter::Counters& rc = rtcp_->counters();
  std::snprintf(line, sizeof line, "rtcp: %llu reports sent (%llu SR), %llu received (%llu blocks about us), BYE %s",
                (unsigned long long)rc.sent, (unsigned long long)rc.sender_reports, (unsigned long long)rc.received,
                (unsigned long long)rc.report_blocks, bye ? "sent" : "not sent (no connection)");
  log(line);
  video_sender_.reset();
  pacer_.reset();  // cancels its timer; queued packets are dropped
  rtcp_.reset();   // after the pacer, which counts into it
  keyframes_.reset();
  history_.reset();  // after the pacer, which stores into it
  nack_messages_ = resends_sent_ = 0;
  srtp_us_ = srtp_packets_ = 0;
}

void LocalStreamer::close_peer_connection() {
  stop_video();  // before the PeerConnection it sends through goes away
  if (pc_) pc_->close();
  pc_.reset();
}

void LocalStreamer::new_peer_connection() {
  close_peer_connection();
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
  pc_ = std::make_unique<PeerConnection>(loop_, config_);  // one call = one PeerConnection
  pc_->on_log = [this](const std::string& s) { log(s); };
  // Trickle ICE: each local candidate becomes a message the moment it is found.
  pc_->on_ice_candidate = [this](const IceCandidate& c) {
    Message m;
    m.type = MessageType::Candidate;
    m.candidate = c;
    if (on_message) on_message(m);
  };
  pc_->on_ice_gathering_complete = [this] {
    Message m;
    m.type = MessageType::EndOfCandidates;
    if (on_message) on_message(m);
  };
  // Step 32: the viewer's RTCP, decrypted, to this stream's reporter.
  pc_->on_rtcp = [this](const uint8_t* p, size_t n) {
    if (rtcp_) rtcp_->on_rtcp(p, n);
  };
  pc_->on_ice_connection_state = [this](ice::State s) {
    if (on_ice_connection_state) on_ice_connection_state(s);
  };
  pc_->on_connection_state = [this](ConnectionState s) {
    if (on_connection_state) on_connection_state(s);
    // Step 31: media flows exactly while the connection is up. (Called from
    // inside the PeerConnection: attaching and detaching are fine here,
    // destroying the PeerConnection would not be.)
    if (s == ConnectionState::Connected) start_video();
    else if (s == ConnectionState::Failed || s == ConnectionState::Closed) stop_video();
  };
}

void LocalStreamer::send_offer() {
  new_peer_connection();
  std::string error;
  auto offer = pc_->create_offer(&error);
  if (!offer || !pc_->set_local_description(*offer, &error)) return log("cannot offer: " + error);
  Message m;
  m.type = MessageType::Offer;
  m.sdp = offer->sdp;
  // The offer goes out BEFORE any candidate: set_local_description started the
  // gathering, but candidates are reported from the event loop, never from inside it.
  if (on_message) on_message(m);
}

void LocalStreamer::handle(const Message& m) {
  std::string error;
  switch (m.type) {
    case MessageType::Offer: {
      new_peer_connection();  // their offer replaces whatever we had
      if (!pc_->set_remote_description({SdpType::Offer, m.sdp}, &error)) return log("offer rejected: " + error);
      auto answer = pc_->create_answer(&error);
      if (!answer || !pc_->set_local_description(*answer, &error)) return log("cannot answer: " + error);
      Message out;
      out.type = MessageType::Answer;
      out.sdp = answer->sdp;
      if (on_message) on_message(out);
      break;
    }
    case MessageType::RequestOffer:
      send_offer();
      break;
    case MessageType::Answer:
      if (!pc_) return log("answer, but there is no session: ignored");
      if (!pc_->set_remote_description({SdpType::Answer, m.sdp}, &error)) return log("answer rejected: " + error);
      log("negotiation complete");
      break;
    case MessageType::Candidate:
      if (!pc_) return log("candidate, but there is no session: ignored");
      // Not an error for the session: e.g. a browser's mDNS candidate, which we
      // cannot use (its address shows up later as peer-reflexive).
      if (!pc_->add_ice_candidate(m.candidate, &error)) log("remote candidate skipped: " + error);
      break;
    case MessageType::EndOfCandidates:
      if (pc_) pc_->end_of_remote_candidates();
      break;
    case MessageType::Bye:
      close_peer_connection();
      break;
    case MessageType::IceServers:
      // For the sessions that START after this; a running one keeps its own.
      config_.ice.stun_servers = m.stun_servers;
      config_.ice.policy = m.policy;
      log("ICE servers set: " + std::to_string(m.stun_servers.size()) + " STUN, policy " +
          (m.policy == ice::TransportPolicy::All ? "all" : "relay"));
      break;
    case MessageType::Ready:
      break;  // ours to send, not to receive
  }
}

}  // namespace wr::pc
