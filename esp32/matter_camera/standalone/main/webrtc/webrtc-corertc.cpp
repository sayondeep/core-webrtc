/*
   CoreRTC in place of KVS: see webrtc-corertc.h.
*/

#include "webrtc-corertc.h"

#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <string>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <platform/CHIPDeviceLayer.h>

#include "core/loop.h"
#include "media/camera_source.h"
#include "media/frame_bus.h"
#include "pc/local_streamer.h"
#include "wr_camera.h"

using namespace wr;

static const char *TAG = "corertc";

// The callbacks of one session, used only on Matter's thread. `alive` turns
// false when the CoreRtcPeerConnection goes (also on Matter's thread), so a
// message our loop sent just before that finds nobody instead of a freed object.
struct CoreRtcPeerConnection::Hooks {
    pc::SessionId id = 0;
    bool alive = true;
    bool told_connected = false;
    OnLocalDescriptionCallback onLocalDescription;
    OnICECandidateCallback onICECandidate;
    OnConnectionStateCallback onConnectionState;
};

namespace {

// Run `fn` on Matter's thread (thread-safe; from our loop).
void on_matter_thread(std::function<void()> fn)
{
    auto *heap = new std::function<void()>(std::move(fn));
    chip::DeviceLayer::PlatformMgr().ScheduleWork(
        [](intptr_t arg) {
            auto *f = reinterpret_cast<std::function<void()> *>(arg);
            (*f)();
            delete f;
        },
        reinterpret_cast<intptr_t>(heap));
}

// The device: camera, frame bus, streamer, and the loop they run on.
struct Device {
    EventLoop loop;
    std::unique_ptr<wr_camera::P4Camera> camera;
    std::unique_ptr<media::CameraSource> source;
    std::unique_ptr<media::FrameBus> bus;
    std::unique_ptr<pc::LocalStreamer> streamer;

    std::mutex mutex;  // guards `sessions` (Matter's thread adds/removes, our loop looks up)
    std::map<pc::SessionId, std::shared_ptr<CoreRtcPeerConnection::Hooks>> sessions;
    pc::SessionId next_id = 1;

    std::shared_ptr<CoreRtcPeerConnection::Hooks> find(pc::SessionId id)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = sessions.find(id);
        return it == sessions.end() ? nullptr : it->second;
    }
};

Device *g_device = nullptr;

// Our loop -> Matter: what the streamer says about a session.
void from_streamer(const pc::Message &m)
{
    std::shared_ptr<CoreRtcPeerConnection::Hooks> hooks = g_device->find(m.session);
    if (!hooks) return;  // a session Matter already ended
    switch (m.type) {
    case pc::MessageType::Offer:
    case pc::MessageType::Answer: {
        const SDPType type = m.type == pc::MessageType::Offer ? SDPType::Offer : SDPType::Answer;
        std::string sdp = m.sdp;
        on_matter_thread([hooks, sdp, type] {
            if (hooks->alive && hooks->onLocalDescription) hooks->onLocalDescription(sdp, type);
        });
        break;
    }
    case pc::MessageType::Candidate: {
        std::string line = m.candidate.candidate;  // "candidate:..." as Matter's ICECandidateStruct carries it
        std::string mid = m.candidate.sdp_mid;     // and its media line (SDPMid / SDPMLineIndex)
        int index = m.candidate.sdp_mline_index;
        on_matter_thread([hooks, line, mid, index] {
            if (hooks->alive && hooks->onICECandidate) hooks->onICECandidate(line, mid, index);
        });
        break;
    }
    case pc::MessageType::Bye:  // the streamer ended it (failed, timed out, out of resources)
        ESP_LOGI(TAG, "#%u ended by the streamer: %s", unsigned(m.session), pc::reason_name(m.reason));
        on_matter_thread([hooks] {
            if (hooks->alive && hooks->onConnectionState) hooks->onConnectionState(false);
        });
        break;
    default:
        break;  // end of candidates: Matter has no message for it
    }
}

void device_task(void *)
{
    Device &d = *g_device;
    // Step 37's camera: SC2336 at 1080p25 through the hardware encoder.
    wr_camera::Config cc;
    std::string why;
    d.camera = wr_camera::P4Camera::open(cc, &why);
    if (!d.camera) {
        ESP_LOGE(TAG, "camera: %s", why.c_str());
        vTaskDelete(nullptr);
        return;
    }
    media::CameraSource::Options co;
    co.core = 1;  // away from the network loop on core 0
    d.source = std::make_unique<media::CameraSource>(d.loop, *d.camera, co);
    d.bus = std::make_unique<media::FrameBus>(d.source.get());

    // What this camera offers, with the level its encoder really writes (Step 36).
    pc::Configuration config;
    config.media.push_back(pc::camera_video_capability());
    for (sdp::Codec &c : config.media[0].codecs) {
        size_t at = c.fmtp.find("profile-level-id=");
        if (c.is("H264") && at != std::string::npos) c.fmtp.replace(at + 17, 6, d.camera->profile_level_id());
    }
    // In the home (Step 41's scope): host candidates only, no STUN or TURN.
    d.streamer = std::make_unique<pc::LocalStreamer>(d.loop, config);
    rtp::Pacer::Config pacing;
    pacing.rate_bps = cc.bitrate * 5;  // Step 37: keyframes must clear the pacer well inside a frame time
    d.streamer->set_video(d.bus.get(), pacing);
    d.streamer->on_log = [](const std::string &s) { std::printf("   %s\n", s.c_str()); };
    d.streamer->on_message = from_streamer;
    d.streamer->on_connection_state = [](pc::SessionId id, pc::ConnectionState st) {
        std::shared_ptr<CoreRtcPeerConnection::Hooks> hooks = g_device->find(id);
        if (!hooks) return;
        ESP_LOGI(TAG, "#%u connection %s", unsigned(id), pc::state_name(st));
        if (st == pc::ConnectionState::Connected) {
            on_matter_thread([hooks] {
                if (!hooks->alive || hooks->told_connected || !hooks->onConnectionState) return;
                hooks->told_connected = true;
                hooks->onConnectionState(true);
            });
        }
        // Failed and Closed reach Matter as the streamer's Bye (from_streamer).
    };
    ESP_LOGI(TAG, "ready: camera %dx%d at %d fps, %.1f Mbit/s, profile-level-id %s", cc.width, cc.height, cc.fps,
             cc.bitrate / 1e6, d.camera->profile_level_id().c_str());
    d.loop.run();
    vTaskDelete(nullptr);
}

// Matter -> our loop.
void to_streamer(pc::Message m)
{
    if (!g_device) {
        ESP_LOGE(TAG, "%s before corertc_init(): dropped", pc::type_name(m.type));
        return;
    }
    g_device->loop.post([m] { g_device->streamer->handle(m); });
}

}  // namespace

void corertc_init()
{
    if (g_device) return;
    g_device = new Device();
    // The loop's stack in internal RAM: the stack's code paths are deep
    // (DTLS handshake), and Matter's own PSRAM settings are not ours.
    xTaskCreatePinnedToCore(device_task, "corertc", 16384, nullptr, 5, nullptr, 0);
}

// ---------------------------------------------------------------- one session

CoreRtcPeerConnection::CoreRtcPeerConnection() : mHooks(std::make_shared<Hooks>())
{
    corertc_init();  // in case Matter asks before the first IP address event
    std::lock_guard<std::mutex> lock(g_device->mutex);
    mHooks->id = g_device->next_id++;
    if (g_device->next_id == 0) g_device->next_id = 1;  // 0 is the default session: not used here
    g_device->sessions[mHooks->id] = mHooks;
    ESP_LOGI(TAG, "#%u session created", unsigned(mHooks->id));
}

CoreRtcPeerConnection::~CoreRtcPeerConnection()
{
    mHooks->alive = false;  // callbacks already scheduled will find nobody
    {
        std::lock_guard<std::mutex> lock(g_device->mutex);
        g_device->sessions.erase(mHooks->id);
    }
    pc::Message bye;
    bye.type = pc::MessageType::Bye;
    bye.session = mHooks->id;
    bye.reason = pc::EndReason::Hangup;
    to_streamer(bye);  // unknown to the streamer already? It ignores it.
}

void CoreRtcPeerConnection::SetCallbacks(OnLocalDescriptionCallback onLocalDescription, OnICECandidateCallback onICECandidate,
                                         OnConnectionStateCallback onConnectionState, OnTrackCallback)
{
    mHooks->onLocalDescription = std::move(onLocalDescription);
    mHooks->onICECandidate = std::move(onICECandidate);
    mHooks->onConnectionState = std::move(onConnectionState);
}

void CoreRtcPeerConnection::Close()
{
    pc::Message bye;
    bye.type = pc::MessageType::Bye;
    bye.session = mHooks->id;
    bye.reason = pc::EndReason::Hangup;
    to_streamer(bye);
}

void CoreRtcPeerConnection::CreateOffer(uint16_t matterSessionId)
{
    ESP_LOGI(TAG, "#%u offer requested (Matter session %u)", unsigned(mHooks->id), matterSessionId);
    pc::Message m;
    m.type = pc::MessageType::RequestOffer;
    m.session = mHooks->id;
    to_streamer(m);
}

void CoreRtcPeerConnection::CreateAnswer()
{
    // Nothing to do: the streamer answers the offer it was given (SetRemoteDescription).
}

void CoreRtcPeerConnection::SetRemoteDescription(const std::string &sdp, SDPType type)
{
    if (type != SDPType::Offer && type != SDPType::Answer) {
        ESP_LOGE(TAG, "#%u remote description of type %d: not supported", unsigned(mHooks->id), int(type));
        return;
    }
    pc::Message m;
    m.type = type == SDPType::Offer ? pc::MessageType::Offer : pc::MessageType::Answer;
    m.session = mHooks->id;
    m.sdp = sdp;
    to_streamer(m);
}

void CoreRtcPeerConnection::AddRemoteCandidate(const std::string &candidate, const std::string &mid)
{
    pc::Message m;
    m.type = pc::MessageType::Candidate;
    m.session = mHooks->id;
    m.candidate.candidate = candidate;
    m.candidate.sdp_mid = mid;
    to_streamer(m);
}

std::shared_ptr<WebRTCTrack> CoreRtcPeerConnection::AddTrack(MediaType)
{
    return nullptr;  // media comes from the frame bus inside the streamer, not through tracks
}

std::shared_ptr<WebRTCPeerConnection> CreateWebRTCPeerConnection()
{
    return std::make_shared<CoreRtcPeerConnection>();
}
