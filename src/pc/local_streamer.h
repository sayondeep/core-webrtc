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
// session. (Several viewers at once: Step 45.)

#pragma once

#include <functional>
#include <memory>
#include <string>

#include "core/loop.h"
#include "pc/parts.h"
#include "pc/peer_connection.h"

namespace wr::pc {

// What a camera with one H.264 video stream offers: Constrained Baseline 3.1,
// packetization-mode 1, sendonly, with a fresh SSRC and CNAME.
sdp::MediaCapability camera_video_capability();

class LocalStreamer : public Streamer {
 public:
  LocalStreamer(EventLoop& loop, Configuration config) : loop_(loop), config_(std::move(config)) {}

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
  void send_offer();
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  EventLoop& loop_;
  Configuration config_;
  std::unique_ptr<PeerConnection> pc_;
};

}  // namespace wr::pc
