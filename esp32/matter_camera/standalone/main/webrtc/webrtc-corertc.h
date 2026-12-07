/*
   CoreRTC in place of KVS: the example's WebRTCPeerConnection (webrtc-abstract.h)
   implemented with the CoreRTC stack (this repository's src/pc).

   For now a STUB that only logs what Matter asks for: it lets the example be
   built and commissioned on the ESP32-P4 + C5 core board with ESP-IDF 6.2
   before the stack is wired in.
*/

#pragma once

#include "webrtc-abstract.h"

class CoreRtcPeerConnection : public WebRTCPeerConnection {
public:
    CoreRtcPeerConnection();
    void SetCallbacks(OnLocalDescriptionCallback onLocalDescription, OnICECandidateCallback onICECandidate,
                      OnConnectionStateCallback onConnectionState, OnTrackCallback onTrack) override;
    void Close() override;
    void CreateOffer(uint16_t sessionId) override;
    void CreateAnswer() override;
    void SetRemoteDescription(const std::string &sdp, SDPType type) override;
    void AddRemoteCandidate(const std::string &candidate, const std::string &mid) override;
    std::shared_ptr<WebRTCTrack> AddTrack(MediaType mediaType) override;

private:
    unsigned mId;
};
