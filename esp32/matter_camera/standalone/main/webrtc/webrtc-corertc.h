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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "webrtc-abstract.h"

// Start the camera and the streamer (once; later calls do nothing).
void corertc_init();

// A tap on the camera's frame bus for a recorder (Push AV, track C1): every
// encoded frame the viewers get, as Annex B with its capture time, keyframe
// flag and frame counter. The tap is one more sink of the bus: while it is
// wanted the camera runs, with or without viewers. Any thread, before or
// after corertc_init(); the tap itself is called on our loop's thread and
// must not block.
using CoreRtcFrameTap =
    std::function<void(const uint8_t *annex_b, size_t size, int64_t capture_us, bool keyframe, int64_t index)>;
void corertc_set_frame_tap(CoreRtcFrameTap tap);  // once, before it is wanted
void corertc_frames_wanted(bool wanted);
void corertc_request_keyframe();  // the one encoder: every sink sees the keyframe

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
