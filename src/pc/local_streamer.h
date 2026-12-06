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
// One viewer at a time for now: a new Offer or RequestOffer replaces the
// session. (Several viewers at once: Step 42.)
//
// Step 31 — VIDEO. Given a frame bus (set_video), the streamer starts sending
// the moment the connection is "connected" (ICE has a path AND DTLS made the
// SRTP keys):
//
//   frame bus ──> rtp::VideoSender ──> rtp::Pacer ──> PeerConnection::send_rtp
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
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "media/frame_bus.h"
#include "pc/parts.h"
#include "pc/peer_connection.h"
#include "rtp/keyframe_requests.h"
#include "rtp/pacer.h"
#include "rtp/packet_history.h"
#include "rtp/rtcp_reporter.h"
#include "rtp/video_sender.h"

namespace wr::pc {

// What a camera with one H.264 video stream offers: Constrained Baseline 3.1,
// packetization-mode 1, sendonly, with a fresh SSRC and CNAME.
sdp::MediaCapability camera_video_capability();

class LocalStreamer : public Streamer {
 public:
  LocalStreamer(EventLoop& loop, Configuration config) : loop_(loop), config_(std::move(config)) {}
  ~LocalStreamer();

  // Step 31: where the video comes from, and how fast to pace it. Call before
  // the first session; the bus must outlive the streamer.
  void set_video(media::FrameBus* bus, const rtp::Pacer::Config& pacing = {}) {
    video_bus_ = bus;
    pacing_ = pacing;
  }
  const rtp::VideoSender* video_sender() const { return video_sender_.get(); }
  const rtp::Pacer* pacer() const { return pacer_.get(); }
  const rtp::RtcpReporter* rtcp() const { return rtcp_.get(); }  // Step 32
  // Step 32: how often to send SR (1 s, randomised 0.5-1.5x). Tests use less.
  void set_rtcp_interval_ms(int64_t ms) { rtcp_interval_ms_ = ms; }
  // Step 33: for testing recovery, lose RTP packets on purpose, at random, one in N on average (0: none).
  void set_loss_simulation(uint32_t one_in_n) { drop_one_in_ = one_in_n; }
  // Step 33: false = ignore the viewer's PLI / FIR (only to show what they are for).
  // Chrome sends PLI even when the SDP did not agree on it, so leaving them out
  // of the SDP is not enough to switch them off.
  void set_keyframe_requests(bool on) { keyframe_requests_on_ = on; }
  const rtp::KeyframeRequests* keyframe_requests() const { return keyframes_.get(); }
  // Step 34: false = no history, NACKs ignored (to compare). Before the session.
  void set_retransmission(bool on) { retransmission_on_ = on; }
  const rtp::PacketHistory* packet_history() const { return history_.get(); }
  uint64_t nack_messages() const { return nack_messages_; }
  uint64_t resends_sent() const { return resends_sent_; }
  uint64_t dropped_on_purpose() const { return dropped_on_purpose_; }

  void handle(const Message& m) override;

  // Start a call from our side, without being asked (flow 3: the camera offers).
  void call() { send_offer(); }

  std::function<void(const std::string&)> on_log;
  std::function<void(ice::State)> on_ice_connection_state;
  std::function<void(ConnectionState)> on_connection_state;  // Step 20: ICE + DTLS

  const PeerConnection* peer_connection() const { return pc_.get(); }
  const Configuration& configuration() const { return config_; }

 private:
  void new_peer_connection();
  void close_peer_connection();
  void send_offer();
  void start_video();  // Step 31
  void stop_video();
  void keyframe_request(const char* what);  // Step 33
  void nack(const std::vector<uint16_t>& seqs);  // Step 34
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  EventLoop& loop_;
  Configuration config_;
  std::unique_ptr<PeerConnection> pc_;
  // Step 31. Destroyed before pc_ (they send through it): see stop_video().
  media::FrameBus* video_bus_ = nullptr;
  rtp::Pacer::Config pacing_;
  int64_t rtcp_interval_ms_ = 1000;
  std::unique_ptr<rtp::RtcpReporter> rtcp_;  // Step 32. Before pacer_: the pacer counts into it
  std::unique_ptr<rtp::KeyframeRequests> keyframes_;  // Step 33
  std::unique_ptr<rtp::PacketHistory> history_;       // Step 34. Before pacer_: the pacer stores into it
  bool retransmission_on_ = true;
  Bytes srtp_buf_;  // the packet being sent, encrypted
  uint64_t nack_messages_ = 0, resends_sent_ = 0;
  uint32_t drop_one_in_ = 0;
  uint32_t drop_rng_ = 0x2545f491;  // xorshift32 state
  bool keyframe_requests_on_ = true;
  uint64_t dropped_on_purpose_ = 0;
  std::unique_ptr<rtp::Pacer> pacer_;
  std::unique_ptr<rtp::VideoSender> video_sender_;
};

}  // namespace wr::pc
