/*
   CoreRTC in place of KVS: see webrtc-corertc.h. A stub for now.
*/

#include "webrtc-corertc.h"

#include <esp_log.h>

static const char *TAG = "corertc";

CoreRtcPeerConnection::CoreRtcPeerConnection()
{
    static unsigned next = 1;
    mId = next++;
    ESP_LOGI(TAG, "[%u] peer connection created (stub: no WebRTC yet)", mId);
}

void CoreRtcPeerConnection::SetCallbacks(OnLocalDescriptionCallback, OnICECandidateCallback, OnConnectionStateCallback,
                                         OnTrackCallback)
{
}

void CoreRtcPeerConnection::Close()
{
    ESP_LOGI(TAG, "[%u] close", mId);
}

void CoreRtcPeerConnection::CreateOffer(uint16_t sessionId)
{
    ESP_LOGI(TAG, "[%u] create offer for Matter session %u (stub: none sent)", mId, sessionId);
}

void CoreRtcPeerConnection::CreateAnswer()
{
    ESP_LOGI(TAG, "[%u] create answer (stub: none sent)", mId);
}

void CoreRtcPeerConnection::SetRemoteDescription(const std::string &sdp, SDPType type)
{
    ESP_LOGI(TAG, "[%u] remote %s, %u bytes of SDP", mId, type == SDPType::Offer ? "offer" : "answer", unsigned(sdp.size()));
}

void CoreRtcPeerConnection::AddRemoteCandidate(const std::string &candidate, const std::string &mid)
{
    ESP_LOGI(TAG, "[%u] remote candidate (mid %s): %s", mId, mid.c_str(), candidate.c_str());
}

std::shared_ptr<WebRTCTrack> CoreRtcPeerConnection::AddTrack(MediaType)
{
    return nullptr;  // media comes from the stack's own frame bus, not through tracks
}

std::shared_ptr<WebRTCPeerConnection> CreateWebRTCPeerConnection()
{
    return std::make_shared<CoreRtcPeerConnection>();
}
