// pc/local_streamer.h — the real streaming part: Messages in, PeerConnection calls out.
//
// It turns each signaling Message into the JSEP calls of pc/peer_connection.h:
//
//   Offer         new PeerConnection -> set_remote_description -> create_answer
//                 -> set_local_description -> send Answer          (viewer offers)
//   RequestOffer  new PeerConnection -> create_offer -> set_local_description
//                 -> send Offer                                     (camera offers)
//   Answer        set_remote_description
//   Candidate     add_ice_candidate
//   Bye           close the PeerConnection
//
// and each PeerConnection event into a Message: on_ice_candidate -> Candidate,
// gathering complete -> EndOfCandidates.
//
// Step 38 — SEVERAL VIEWERS. Every message names its session (pc/messages.h);
// the streamer keeps a table of them, one Session per viewer, each with its
// own PeerConnection, sender, pacer, RTCP, keyframe limiter and history:
//
//                          ┌> Session 17: VideoSender -> Pacer -> PeerConnection ~~> viewer A
//   camera -> FrameBus ────┼> Session 18: VideoSender -> Pacer -> PeerConnection ~~> viewer B
//            (one encoder) └> Session 23: ...
//
// One encoder for all: each viewer's sender packetizes the same frames (its
// own SSRC, sequence numbers, SRTP keys), and a keyframe asked for by one
// viewer goes to everybody.
//
//   - Offer / RequestOffer for a session we have: it is replaced (one viewer
//     starting over). For a new one when the table is full (max_sessions):
//     Bye{OutOfResources}, nothing created.
//   - A session ENDS (and its slot is free) when signaling says Bye, or by
//     itself, and then the streamer says Bye towards the viewer:
//       DTLS failed, or ICE lost a path it had (consent)     -> Failed
//       the viewer closed DTLS (close_notify)                -> Hangup
//       not connected within the setup timeout               -> SetupTimeout
//       the offer or answer could not be used                -> Failed
//   - REMOVING one safely. peer_connection.h: never close or destroy a
//     PeerConnection from inside one of its own callbacks; but a session may
//     have to go exactly there (it failed; or a Bye arrives re-entrantly: we
//     send a candidate, the WebSocket send fails, the harness reports the
//     viewer gone, and handle(Bye) runs before on_ice_candidate returns).
//     So each Session counts how deep we are inside its code (busy). Not
//     busy: closed and destroyed at once. Busy: video stopped at once, the
//     object moved to a graveyard and destroyed from the event loop a moment
//     later, when nothing of it is on the stack.
//
// Step 31 — VIDEO. Given a frame bus (set_video), the streamer starts sending
// the moment the connection is "connected" (ICE has a path AND DTLS made the
// SRTP keys):
//
//   frame bus ──> rtp::VideoSender ──> rtp::Pacer ──> PeerConnection::send_rtp
//
// Step 39: every session's pacer is a member of ONE rtp::PacerGroup: the
// viewers share the link, so they share its budget (see rtp/pacer.h).
//                 (packets with the       (spread out      (SRTP, then ICE's
//                  negotiated PT, SSRC)    in time)          selected pair)
//
// The viewer can decode nothing before a keyframe: the first sink starts the
// source (which begins with one); joining a running stream asks for one. On
// failure, close or a new session it detaches; the source stops when no sink
// is left (Step 30a).
//
// Step 32 — RTCP. Next to the sender, an rtp::RtcpReporter for the same SSRC:
//
//   pacer ──packet left──> reporter counts it     (packets and bytes for the SR)
//   reporter ──SR + SDES, ~1/s──> PeerConnection::send_rtcp (SRTCP)
//   PeerConnection::on_rtcp ──the viewer's RR──> reporter: loss, jitter, RTT
//
// and when the stream stops while the connection is still up: SR + SDES + BYE.
//
// Step 33 — KEYFRAME REQUESTS. The viewer's PLI / FIR (and our own request
// when joining a running stream) go through rtp::KeyframeRequests, which
// passes on only the ones a keyframe already sent or coming does not answer:
//
//   reporter ──PLI/FIR──> KeyframeRequests ──> FrameBus::request_keyframe
//   sender ──every keyframe handed to the pacer──> KeyframeRequests
//
// Step 34 — RESENDING. Every packet is encrypted as it leaves the pacer and
// kept (encrypted) in an rtp::PacketHistory for about a second:
//
//   reporter ──NACK: seqs──> PacketHistory ──found, allowed──> Pacer (front of the queue)
//            ──> PeerConnection::send_srtp_packet (the same bytes again: no crypto)

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "media/frame_bus.h"
#include "pc/parts.h"
#include "pc/peer_connection.h"
#include "rtp/keyframe_requests.h"
#include "rtp/bitrate_controller.h"
#include "rtp/pacer.h"
#include "rtp/packet_history.h"
#include "rtp/rtcp_reporter.h"
#include "rtp/video_sender.h"

namespace wr::pc {

// What a camera with one H.264 video stream offers: Constrained Baseline 3.1,
// packetization-mode 1, sendonly, with a fresh SSRC and CNAME.
sdp::MediaCapability camera_video_capability();

// Step 36 — say what the stream REALLY is. profile-level-id is three bytes
// copied from the SPS: profile_idc, the constraint flags, level_idc. The
// capability above says 42e01f (Constrained Baseline, level 3.1: 720p30 at
// most); the P4's encoder writes 42c029 (level 4.1) into its 1080p stream.
// The PROFILE decides whether the two sides match (sdp/negotiate.cpp); the
// LEVEL says how much a decoder must manage: picture size x frame rate, and
// bitrate. (With level-asymmetry-allowed=1 each side's level formally states
// what it can RECEIVE; a send-only camera has nothing to receive, and
// browsers decode above the level they list. We still announce the truth.)
//
// Returns e.g. "42c029" from the first SPS of an Annex B stream, "" if it has none.
std::string h264_profile_level_id(const uint8_t* annex_b, size_t len);
// Puts that into the capability's H.264 fmtp. False if the stream has no SPS.
bool use_profile_level_of(sdp::MediaCapability& video, const uint8_t* annex_b, size_t len);

class LocalStreamer : public Streamer {
 public:
  // One viewer's session (Step 38). Read-only from outside.
  class Session {
   public:
    SessionId id() const { return id_; }
    const PeerConnection* peer_connection() const { return pc_.get(); }
    const rtp::VideoSender* video_sender() const { return video_sender_.get(); }
    const rtp::Pacer* pacer() const { return pacer_.get(); }
    const rtp::RtcpReporter* rtcp() const { return rtcp_.get(); }
    const rtp::KeyframeRequests* keyframe_requests() const { return keyframes_.get(); }
    const rtp::PacketHistory* packet_history() const { return history_.get(); }
    uint64_t nack_messages() const { return nack_messages_; }
    uint64_t resends_sent() const { return resends_sent_; }
    double srtp_us_per_packet() const { return srtp_packets_ ? double(srtp_us_) / double(srtp_packets_) : 0; }
    // Step 38b: the time to hand one packet to the socket (ICE -> sendto: on the
    // P4 lwIP and the esp-hosted link to the Wi-Fi chip), microseconds.
    double send_us_per_packet() const { return send_packets_ ? double(send_us_) / double(send_packets_) : 0; }
    uint64_t dropped_on_purpose() const { return dropped_on_purpose_; }

   private:
    friend class LocalStreamer;
    explicit Session(SessionId id) : id_(id) {}

    SessionId id_;
    Configuration config_;  // the device's, with this session's own SSRC and CNAME
    std::unique_ptr<PeerConnection> pc_;
    // Destroyed before pc_ (they send through it): see stop_video().
    std::unique_ptr<rtp::RtcpReporter> rtcp_;           // Step 32. Before pacer_: the pacer counts into it
    std::unique_ptr<rtp::KeyframeRequests> keyframes_;  // Step 33
    std::unique_ptr<rtp::PacketHistory> history_;       // Step 34. Before pacer_: the pacer stores into it
    std::unique_ptr<rtp::Pacer> pacer_;
    std::unique_ptr<rtp::VideoSender> video_sender_;
    Bytes srtp_buf_;  // the packet being sent, encrypted
    // Step 39: an original the link refused (busy), ALREADY encrypted: the
    // retry sends these bytes (SRTP never protects one index twice).
    Bytes held_;
    int32_t held_seq_ = -1;  // its sequence number; -1 = nothing held
    uint64_t nack_messages_ = 0, resends_sent_ = 0;
    uint64_t srtp_us_ = 0, srtp_packets_ = 0;  // Step 36
    uint64_t send_us_ = 0, send_packets_ = 0;  // Step 38b
    uint32_t drop_rng_ = 0x2545f491;            // Step 33: xorshift32 state, the same for every session
    uint64_t dropped_on_purpose_ = 0;
    // Step 38: lifetime.
    int busy_ = 0;               // how many of our frames for this session are on the stack
    bool removed_ = false;       // out of the table: no messages, no callbacks any more
    bool had_ice_path_ = false;  // ICE was connected once (so "failed" means: path lost)
    bool connected_ = false;     // "connected" was reached (the setup deadline is met)
    EventLoop::TimerId setup_timer_ = 0;
  };

  LocalStreamer(EventLoop& loop, Configuration config) : loop_(loop), config_(std::move(config)) {}
  ~LocalStreamer();
  LocalStreamer(const LocalStreamer&) = delete;
  LocalStreamer& operator=(const LocalStreamer&) = delete;

  // Step 31: where the video comes from, and how fast to pace it. Call before
  // the first session; the bus must outlive the streamer.
  void set_video(media::FrameBus* bus, const rtp::Pacer::Config& pacing = {}) {
    video_bus_ = bus;
    pacing_ = pacing;
  }
  // Step 32: how often to send SR (1 s, randomised 0.5-1.5x). Tests use less.
  void set_rtcp_interval_ms(int64_t ms) { rtcp_interval_ms_ = ms; }
  // Step 33: for testing recovery, lose RTP packets on purpose, at random, one in N on average (0: none).
  // Every session draws from the same fixed seed: one viewer gets the same losses on every run.
  void set_loss_simulation(uint32_t one_in_n) { drop_one_in_ = one_in_n; }
  // Step 33: false = ignore the viewer's PLI / FIR (only to show what they are for).
  // Chrome sends PLI even when the SDP did not agree on it, so leaving them out
  // of the SDP is not enough to switch them off.
  void set_keyframe_requests(bool on) { keyframe_requests_on_ = on; }
  // Step 34: false = no history, NACKs ignored (to compare). Before the session.
  void set_retransmission(bool on) { retransmission_on_ = on; }
  // Step 38: how many viewers at once (default 3: what the P4 can encrypt, Step 36).
  void set_max_sessions(size_t n) { max_sessions_ = n; }
  size_t max_sessions() const { return max_sessions_; }
  // Step 38: a session that is not "connected" this long after it began is ended (SetupTimeout).
  void set_setup_timeout_ms(int64_t ms) { setup_timeout_ms_ = ms; }
  // Step 39b: adapt the encoder's bitrate between these (rtp/bitrate_controller.h);
  // `max_bps` is what the encoder was set up with, and where it starts.
  // Not called = a fixed bitrate (the file source in tests, the steps before).
  void set_bitrate_range(uint32_t min_bps, uint32_t max_bps) {
    rtp::BitrateController::Config c;
    c.min_bps = min_bps;
    c.max_bps = max_bps;
    bitrate_ = std::make_unique<rtp::BitrateController>(c);
  }
  const rtp::BitrateController* bitrate_controller() const { return bitrate_.get(); }

  void handle(const Message& m) override;

  // Start a call from our side, without being asked (flow 3: the camera offers),
  // in the session the signaling part named.
  void call(SessionId session = 0);

  // Step 38: the sessions. A pointer is valid until the next message or loop turn.
  const Session* session(SessionId id) const;
  std::vector<SessionId> session_ids() const;
  size_t session_count() const { return sessions_.size(); }
  uint64_t sessions_refused() const { return refused_; }

  // The FIRST session's (lowest id; nullptr / 0 with none): what a program
  // or test with one viewer at a time reads.
  const PeerConnection* peer_connection() const { return first() ? first()->peer_connection() : nullptr; }
  const rtp::VideoSender* video_sender() const { return first() ? first()->video_sender() : nullptr; }
  const rtp::Pacer* pacer() const { return first() ? first()->pacer() : nullptr; }
  const rtp::PacerGroup* pacer_group() const { return pacer_group_.get(); }  // Step 39
  const rtp::RtcpReporter* rtcp() const { return first() ? first()->rtcp() : nullptr; }  // Step 32
  const rtp::KeyframeRequests* keyframe_requests() const { return first() ? first()->keyframe_requests() : nullptr; }
  const rtp::PacketHistory* packet_history() const { return first() ? first()->packet_history() : nullptr; }
  uint64_t nack_messages() const { return first() ? first()->nack_messages() : 0; }
  uint64_t resends_sent() const { return first() ? first()->resends_sent() : 0; }
  // Step 36: what SRTP costs here, measured where it happens: the average
  // time to encrypt + sign one packet (microseconds), since the session began.
  double srtp_us_per_packet() const { return first() ? first()->srtp_us_per_packet() : 0; }
  uint64_t dropped_on_purpose() const { return dropped_on_purpose_; }  // all sessions

  std::function<void(const std::string&)> on_log;
  std::function<void(SessionId, ice::State)> on_ice_connection_state;
  std::function<void(SessionId, ConnectionState)> on_connection_state;  // Step 20: ICE + DTLS
  std::function<void(SessionId, EndReason)> on_session_ended;           // Step 38: removed, for whatever reason

  const Configuration& configuration() const { return config_; }

 private:
  // Marks a Session busy while one of our frames for it is on the stack.
  struct Busy {
    explicit Busy(Session& s) : s_(s) { s_.busy_++; }
    ~Busy() { s_.busy_--; }
    Session& s_;
  };

  const Session* first() const { return sessions_.empty() ? nullptr : sessions_.begin()->second.get(); }
  Session* find(SessionId id);
  Session* admit(SessionId id);  // a new session, or nullptr (refused: Bye{OutOfResources} sent)
  void hook_up(Session& s);      // its PeerConnection's callbacks
  void remove(Session& s, EndReason reason, bool tell_viewer);
  void bury(std::unique_ptr<Session> s);  // close and destroy, now
  void reap();                            // the graveyard, from the loop
  void send(Session& s, Message m);       // stamped with the session; nothing once removed
  void send_offer(Session& s);
  void handle_message(const Message& m);  // handle(), timed
  void on_state(Session& s, ConnectionState st);
  void start_video(Session& s);  // Step 31
  void stop_video(Session& s);
  void keyframe_request(Session& s, const char* what);  // Step 33
  void nack(Session& s, const std::vector<uint16_t>& seqs);  // Step 34
  void update_pacing_rate();  // Step 39: the shared pacer's rate for the viewers now
  void bitrate_tick();        // Step 39b: once a second while anyone watches
  void log(const std::string& line) {
    if (on_log && !destroying_) on_log(line);
  }
  void log(const Session& s, const std::string& line) {
    log(s.id_ == 0 ? line : "#" + std::to_string(s.id_) + " " + line);
  }

  EventLoop& loop_;
  Configuration config_;
  // Step 39: one budget for every viewer's pacer (rtp/pacer.h). Declared
  // before the sessions so it is destroyed after their pacers.
  std::unique_ptr<rtp::PacerGroup> pacer_group_;
  // Step 39b: one controller, as there is one encoder.
  std::unique_ptr<rtp::BitrateController> bitrate_;
  EventLoop::TimerId bitrate_timer_ = 0;
  uint64_t bitrate_last_drops_ = 0;  // the group's drop count at the last tick
  uint64_t bitrate_last_busy_ = 0;   // and its busy count
  int64_t bitrate_last_us_ = 0;      // reports newer than this are fresh
  std::map<SessionId, std::unique_ptr<Session>> sessions_;
  std::vector<std::unique_ptr<Session>> graveyard_;  // removed while busy: destroyed by reap()
  EventLoop::TimerId reap_timer_ = 0;
  size_t max_sessions_ = 3;
  int64_t setup_timeout_ms_ = 30000;
  uint64_t refused_ = 0;
  uint64_t unknown_session_logs_ = 0;
  bool destroying_ = false;
  // Step 31
  media::FrameBus* video_bus_ = nullptr;
  rtp::Pacer::Config pacing_;
  int64_t rtcp_interval_ms_ = 1000;
  bool retransmission_on_ = true;  // Step 34
  uint32_t drop_one_in_ = 0;       // Step 33
  bool keyframe_requests_on_ = true;
  uint64_t dropped_on_purpose_ = 0;
};

}  // namespace wr::pc
