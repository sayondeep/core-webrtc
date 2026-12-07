/*
   CoreRTC in place of KVS: the example's WebRTCPeerConnection (webrtc-abstract.h)
   implemented with the CoreRTC stack (this repository's src/: pc::LocalStreamer).

   One device-wide setup, made by corertc_init() where the example started KVS
   (webrtc_init(), on the first IP address): the P4 camera and its hardware
   encoder (esp32/components/wr_camera) -> frame bus -> pc::LocalStreamer, all
   on ONE event loop in its own task. Every CoreRtcPeerConnection is one
   session of that streamer (its own SessionId: a device-local handle, not
   Matter's WebRTCSessionID).

   Two threads meet here:
     Matter's thread calls the WebRTCPeerConnection methods  -> post()ed to our loop
     our loop produces answers, offers, candidates, states    -> ScheduleWork() to Matter's thread
   The example's transport and provider manager are not thread-safe, so their
   callbacks only ever run on Matter's thread, and only while the session's
   object still exists.
*/

#pragma once

#include <cstdint>
#include <memory>

#include "webrtc-abstract.h"

// Start the camera and the streamer (once; later calls do nothing).
void corertc_init();

class CoreRtcPeerConnection : public WebRTCPeerConnection {
public:
    CoreRtcPeerConnection();
    ~CoreRtcPeerConnection() override;  // ends the session (Bye)

    void SetCallbacks(OnLocalDescriptionCallback onLocalDescription, OnICECandidateCallback onICECandidate,
                      OnConnectionStateCallback onConnectionState, OnTrackCallback onTrack) override;
    void Close() override;
    void CreateOffer(uint16_t sessionId) override;
    void CreateAnswer() override;
    void SetRemoteDescription(const std::string &sdp, SDPType type) override;
    void AddRemoteCandidate(const std::string &candidate, const std::string &mid) override;
    std::shared_ptr<WebRTCTrack> AddTrack(MediaType mediaType) override;

    // What our loop may call back into, on Matter's thread (corertc.cpp).
    struct Hooks;

private:
    std::shared_ptr<Hooks> mHooks;
};
