// pc/peer_connection.h — the stack's public API, with the browser's names.
//
// Everything built so far (SDP, ICE) sits behind ONE object per call, used
// exactly like RTCPeerConnection in web/call.html (JSEP, RFC 8829 §3-4):
//
//   the side that ANSWERS                     the side that OFFERS
//   -----------------------------------      -----------------------------------
//   set_remote_description(offer)             offer = create_offer()
//   answer = create_answer()                  set_local_description(offer)
//   set_local_description(answer)             ... send offer, receive answer ...
//   ... send answer ...                       set_remote_description(answer)
//
//   both, at any time after the remote description: add_ice_candidate(...)
//   both, as they are found:                         on_ice_candidate
//
//   signaling state:  stable -> have-remote-offer -> stable     (answerer)
//                     stable -> have-local-offer  -> stable     (offerer)
//
// What each call does inside:
//   create_offer / create_answer   build the SDP (Step 14) with fresh ICE credentials
//   set_local_description          start the ICE agent: gather candidates (Step 15);
//                                  offerer = controlling, answerer = controlled
//   set_remote_description         parse the SDP (Step 13), hand the peer's ICE
//                                  ufrag/pwd to the agent -> checks can be sent (Step 16)
//   add_ice_candidate              a remote candidate for the agent
//
// A PeerConnection knows nothing about HOW offers and candidates travel
// (WebSocket, Matter, a wire between two chips). That is the signaling part's
// job — see pc/parts.h.

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/loop.h"
#include "dtls/certificate.h"
#include "dtls/transport.h"
#include "ice/agent.h"
#include "pc/messages.h"
#include "sdp/negotiate.h"
#include "sdp/sdp.h"
#include "srtp/srtp.h"

namespace wr::pc {

// SdpType, SessionDescription, IceCandidate: pc/messages.h (the link protocol carries them too).

enum class SignalingState { Stable, HaveLocalOffer, HaveRemoteOffer, Closed };
const char* state_name(SignalingState s);

// RTCPeerConnectionState, from the two transports underneath (Step 20):
//   connected  ICE has a pair with consent AND the DTLS handshake is done
//   failed     either of them failed (no path, consent lost, handshake refused)
//   closed     close() was called, or the peer sent close_notify
enum class ConnectionState { New, Connecting, Connected, Failed, Closed };
const char* state_name(ConnectionState s);

// Media packets through SRTP (Step 22), counted.
struct SrtpStats {
  uint64_t rtp_in = 0, rtcp_in = 0;    // authenticated and decrypted
  uint64_t rtp_out = 0, rtcp_out = 0;  // protected and handed to ICE
  uint64_t rejected = 0;               // failed unprotect: forged, replayed, too old ...
  uint64_t before_keys = 0;            // RTP/RTCP while we had no keys: before DTLS connected,
                                       // or after it failed or closed. Dropped.
};

// Step 31 — what the negotiation agreed for one stream WE send: the numbers
// every RTP packet of it must carry.
struct SendParameters {
  std::string mid;            // a=mid of its m-line (BUNDLE: one transport, several m-lines)
  uint8_t payload_type = 0;   // the number the ANSWER kept for the codec (the offerer chose it)
  std::string codec;          // "H264"
  std::string fmtp;           // e.g. packetization-mode=1;profile-level-id=42e01f
  uint32_t ssrc = 0;          // the SSRC OUR description announced (a=ssrc): the receiver matches on it
  std::string cname;          // Step 32: a=ssrc:<ssrc> cname:<name>, repeated in our RTCP SDES
};

// RTCConfiguration, plus what this device can send and receive.
struct Configuration {
  ice::GatherConfig ice;                     // ICE servers + transport policy of this session
  std::vector<sdp::MediaCapability> media;   // e.g. one sendonly H.264 video (a camera)
  // The DTLS certificate (Step 19). Its SHA-256 goes into a=fingerprint. A
  // device makes ONE and shares it between its sessions (LocalStreamer does);
  // when this is empty, the PeerConnection makes its own, like a browser's
  // RTCPeerConnection without the `certificates` option.
  std::shared_ptr<dtls::Certificate> certificate;
  // ICE timing; the defaults are the RFC values (tests shorten them).
  int64_t consent_interval_ms = 5000;
  int64_t consent_timeout_ms = 30000;
};

class PeerConnection {
 public:
  PeerConnection(EventLoop& loop, Configuration config);
  ~PeerConnection();
  PeerConnection(const PeerConnection&) = delete;
  PeerConnection& operator=(const PeerConnection&) = delete;

  // ---- JSEP. On failure: nullopt / false, and *error says why. ----------------------------
  std::optional<SessionDescription> create_offer(std::string* error = nullptr);
  std::optional<SessionDescription> create_answer(std::string* error = nullptr);
  // Takes the description create_offer()/create_answer() just returned, unchanged.
  bool set_local_description(const SessionDescription& d, std::string* error = nullptr);
  bool set_remote_description(const SessionDescription& d, std::string* error = nullptr);
  // A trickled remote candidate. May arrive before our local description is set:
  // it is kept until the ICE agent exists.
  bool add_ice_candidate(const IceCandidate& c, std::string* error = nullptr);
  void end_of_remote_candidates() {}  // nothing to do yet: checks simply run out
  void close();

  // ---- media (Step 22): plain RTP / RTCP in, SRTP / SRTCP out through ICE ----------------------
  // False before DTLS is connected, for a packet SRTP refuses (see srtp::Status),
  // or if ICE cannot send it.
  bool send_rtp(const uint8_t* packet, size_t len);
  bool send_rtcp(const uint8_t* packet, size_t len);
  // Step 34: the two halves of send_rtp, for a sender that keeps what it
  // sent (to resend it after a NACK without encrypting it again):
  //   protect_rtp       plain RTP -> SRTP in `out` (nothing is sent)
  //   send_srtp_packet  an SRTP packet made by protect_rtp, as it is, through ICE
  // Resending the same bytes is safe: the receiver never saw that SRTP index
  // (the packet was lost), and if it did, its replay check drops the copy.
  bool protect_rtp(const uint8_t* packet, size_t len, Bytes& out);
  // Step 39: ice::SendResult::Busy = the link is full right now; the same
  // bytes can be sent again later (they must NOT be protected again).
  ice::SendResult send_srtp_packet(const uint8_t* packet, size_t len);

  // Step 31 — after offer/answer: how to send our stream of this kind
  // ("video"). nullopt before the negotiation is complete, if the m-line was
  // rejected, or if the answer leaves us nothing to send.
  std::optional<SendParameters> send_parameters(const std::string& kind) const;

  // ---- events, called from inside the event loop ----------------------------------------------
  // Do not call close() or destroy the PeerConnection from inside one of these:
  // the code that called it may still use the objects close() frees.
  std::function<void(const IceCandidate&)> on_ice_candidate;  // a local candidate: send it to the peer
  std::function<void()> on_ice_gathering_complete;            // browser: a null candidate
  std::function<void(ice::State)> on_ice_connection_state;
  std::function<void(SignalingState)> on_signaling_state;
  std::function<void(dtls::State)> on_dtls_state;              // Step 20
  std::function<void(ConnectionState)> on_connection_state;   // ICE + DTLS together
  std::function<void(const std::string&)> on_log;             // what happens inside, for learning
  // Step 22: media from the peer, authenticated and decrypted (plain RTP / compound RTCP).
  std::function<void(const uint8_t*, size_t)> on_rtp;
  std::function<void(const uint8_t*, size_t)> on_rtcp;

  SignalingState signaling_state() const { return signaling_state_; }
  ice::State ice_connection_state() const { return agent_ ? agent_->state() : ice::State::New; }
  const ice::Agent* ice_agent() const { return agent_.get(); }  // for tests and logs
  const dtls::Certificate* certificate() const { return config_.certificate.get(); }
  const dtls::Transport* dtls() const { return dtls_.get(); }  // for tests and logs
  ConnectionState connection_state() const { return connection_state_; }
  const SrtpStats& srtp_stats() const { return srtp_stats_; }

 private:
  void set_signaling_state(SignalingState s);
  void start_ice(const sdp::Session& local, ice::Role role);
  void apply_remote_ice(const sdp::Session& remote);
  void on_transport_data(ice::PacketKind kind, const uint8_t* data, size_t len);  // Step 18
  // Step 20
  void create_dtls(dtls::Role role, const sdp::Session& remote);
  void start_dtls();
  void update_connection_state();
  // Step 22
  void start_srtp();
  void stop_srtp();
  void receive_srtp(bool rtcp, const uint8_t* data, size_t len);
  bool send_srtp(bool rtcp, const uint8_t* packet, size_t len);
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  EventLoop& loop_;
  Configuration config_;
  SignalingState signaling_state_ = SignalingState::Stable;
  sdp::LocalParams local_params_;             // credentials + media of THIS connection
  std::optional<sdp::Session> created_;       // what create_offer/create_answer built last
  std::string created_text_;
  SdpType created_type_ = SdpType::Offer;
  std::optional<sdp::Session> local_offer_;   // have-local-offer: waiting for the answer
  std::optional<sdp::Session> remote_offer_;  // have-remote-offer: to be answered
  std::optional<sdp::Session> remote_;        // the current remote description
  std::optional<sdp::Session> local_;         // Step 31: the current local description
  bool we_answered_ = false;                  // which of the two is the answer
  std::unique_ptr<ice::Agent> agent_;
  std::vector<ice::Candidate> early_candidates_;  // remote candidates that came before the agent
  // Step 20. Declared after agent_: destroyed first, while the agent it sends through still exists.
  std::unique_ptr<dtls::Transport> dtls_;
  std::vector<Bytes> early_dtls_;  // DTLS that came before we knew our role (bounded)
  ConnectionState connection_state_ = ConnectionState::New;
  bool closed_ = false;
  bool dtls_unverifiable_ = false;  // the peer's SDP had no sha-256 fingerprint
  std::string certificate_error_;  // why there is no certificate, if there is none
  // Step 22: one key set per direction, made from DTLS's master keys when it connects.
  srtp::Sender srtp_out_;
  srtp::Receiver srtp_in_;
  SrtpStats srtp_stats_;
  // One buffer per direction, reused for every packet (no allocation per packet).
  // Separate, because on_rtp / on_rtcp may answer at once with send_rtcp
  // (a NACK, a PLI) while still holding the received packet.
  Bytes srtp_rx_buf_, srtp_tx_buf_;
  // The log shows the first refusal of each kind (one bit per srtp::Status), then stays quiet.
  uint16_t srtp_rx_refusals_logged_ = 0, srtp_tx_refusals_logged_ = 0;
  bool srtp_first_rtp_logged_ = false;
};

}  // namespace wr::pc
