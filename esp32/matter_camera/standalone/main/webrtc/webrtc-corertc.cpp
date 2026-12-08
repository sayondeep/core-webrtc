/*
   CoreRTC in place of KVS: see webrtc-corertc.h.
*/

#include "webrtc-corertc.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_wifi.h>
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

// The recorder's tap (webrtc-corertc.h): a sink of the bus while it is wanted.
struct FrameTap : media::FrameSink {
    CoreRtcFrameTap fn;
    bool attached = false;  // the loop's own
    void on_frame(const media::FramePtr &f) override
    {
        if (fn) fn(f->data.data(), f->data.size(), f->capture_us, f->keyframe, int64_t(f->index));
    }
};
FrameTap g_tap;
std::atomic<bool> g_tap_wanted{false};

// On our loop: make the bus agree with what was asked last.
void apply_tap()
{
    Device &d = *g_device;
    if (!d.bus) return;
    const bool wanted = g_tap_wanted;
    if (wanted && !g_tap.attached) d.bus->attach(&g_tap);
    if (!wanted && g_tap.attached) d.bus->detach(&g_tap);
    g_tap.attached = wanted;
}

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
    co.core = 1;  // with the network loop (core 1 since Step 39b; it needs ~10 %)
    d.source = std::make_unique<media::CameraSource>(d.loop, *d.camera, co);
    d.bus = std::make_unique<media::FrameBus>(d.source.get());

    // What this camera offers, with the level its encoder really writes (Step 36).
    pc::Configuration config;
    config.media.push_back(pc::camera_video_capability());
    for (sdp::Codec &c : config.media[0].codecs) {
        size_t at = c.fmtp.find("profile-level-id=");
        if (c.is("H264") && at != std::string::npos) c.fmtp.replace(at + 17, 6, d.camera->profile_level_id());
    }
    // ACCEPT the viewer's audio section, send nothing on it (until Step 42).
    // SmartThings' player (C2C, "order: audio/video") shows the first 3 frames
    // and then none when the audio section is rejected, although its WebRTC
    // decodes and renders 30 fps (phone log, 2026-12-09). KVS on this board has
    // no microphone either, but always answers audio (Opus, sendonly, in the
    // video's stream "myKvsVideoStream"), and SmartThings plays it. So: Opus,
    // send only, the same stream id and CNAME as the video. (Not the H.264
    // level: SmartThings offers only 3.1 and plays our 1080p at 4.1.)
    {
        sdp::MediaCapability audio;
        audio.kind = "audio";
        audio.can_send = true;
        audio.can_recv = false;
        sdp::Codec opus;
        opus.payload_type = 111;
        opus.name = "opus";
        opus.clock_rate = 48000;
        opus.channels = 2;
        opus.fmtp = "minptime=10;useinbandfec=1";
        audio.codecs.push_back(opus);
        uint8_t r[4];
        esp_fill_random(r, sizeof r);
        audio.ssrc = uint32_t(r[0]) << 24 | uint32_t(r[1]) << 16 | uint32_t(r[2]) << 8 | r[3];
        audio.cname = config.media[0].cname;  // one participant: the same CNAME as the video
        audio.msid = "wr-stream wr-audio";    // the video's stream: "wr-stream wr-video"
        config.media.push_back(audio);
    }
    // In the home (Step 40's scope): host candidates only, no STUN or TURN.
    d.streamer = std::make_unique<pc::LocalStreamer>(d.loop, config);
    rtp::Pacer::Config pacing;
    // libwebrtc's pacing factor, 2.5 x the bitrate (10 Mbit/s at 4). Step 37
    // used 5 x so a keyframe clears within a frame time, but here the P4 ->
    // C5 -> air path is the bottleneck: at 20 Mbit/s a 1080p keyframe (~115 kB,
    // ~100 packets) overruns esp-hosted's 64-packet queue whenever the Wi-Fi
    // link slows down. At 2.5 x the keyframe takes ~95 ms (2-3 frame times);
    // the pacer's max_queue_ms still bounds the delay.
    pacing.rate_bps = cc.bitrate * 5 / 2;
    d.streamer->set_video(d.bus.get(), pacing);
    // Step 39b: the encoder follows the link: down when the link to the C5
    // refuses packets or a viewer loses much, back up to the configured rate
    // when it is clean. Floor 2 Mbit/s: at 1 Mbit/s the 1080p encoder's
    // quantizer climbs so high that colour goes first (chroma is coded more
    // coarsely than brightness) — seen as a washed-out, greenish-grey picture.
    d.streamer->set_bitrate_range(2'000'000, cc.bitrate);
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
    apply_tap();  // a recorder may have asked for frames before the camera was there
    d.loop.run();
    vTaskDelete(nullptr);
}

// The board's own Wi-Fi link, as the C5 sees it (each call is an esp-hosted
// RPC over SDIO, fine every 5 s): the access point's signal strength at our
// antenna, its channel (1-14 = 2.4 GHz, 36+ = 5 GHz) and the PHY mode the two
// agreed on. A weak RSSI (below about -70 dBm) means low data rates and many
// retries in the air: the queue to the C5 then fills and packets are dropped.
void log_wifi_link()
{
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        ESP_LOGI(TAG, "wifi: not connected");
        return;
    }
    wifi_phy_mode_t mode = WIFI_PHY_MODE_LR;
    const char *mode_name = "?";
    if (esp_wifi_sta_get_negotiated_phymode(&mode) == ESP_OK) {
        switch (mode) {
        case WIFI_PHY_MODE_LR: mode_name = "LR"; break;
        case WIFI_PHY_MODE_11B: mode_name = "11b"; break;
        case WIFI_PHY_MODE_11G: mode_name = "11g"; break;
        case WIFI_PHY_MODE_11A: mode_name = "11a"; break;
        case WIFI_PHY_MODE_HT20: mode_name = "11n HT20"; break;
        case WIFI_PHY_MODE_HT40: mode_name = "11n HT40"; break;
        case WIFI_PHY_MODE_HE20: mode_name = "11ax HE20"; break;
        case WIFI_PHY_MODE_VHT20: mode_name = "11ac VHT20"; break;
        default: break;
        }
    }
    ESP_LOGI(TAG, "wifi: RSSI %d dBm, channel %u (%s), %s", ap.rssi, unsigned(ap.primary),
             ap.primary > 14 ? "5 GHz" : "2.4 GHz", mode_name);
}

// Every 5 s: how busy each core is (FreeRTOS run-time counters: the share
// NOT spent in IDLE0 / IDLE1), the tasks above 3 % of a core (with the core
// they are pinned to, "*" = either), and memory: internal RAM (what DMA, the
// Wi-Fi link and drivers can only use) and PSRAM, free now and lowest ever.
void report_task(void *)
{
    struct Seen {
        UBaseType_t number;
        uint32_t runtime;
    };
    static Seen seen[48];
    size_t seen_n = 0;
    uint32_t last_idle[2] = {0, 0}, last_total = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        static TaskStatus_t tasks[48];
        configRUN_TIME_COUNTER_TYPE total = 0;
        UBaseType_t n = uxTaskGetSystemState(tasks, 48, &total);
        uint32_t idle[2] = {last_idle[0], last_idle[1]};
        for (UBaseType_t i = 0; i < n; i++) {
            if (std::strcmp(tasks[i].pcTaskName, "IDLE0") == 0) idle[0] = uint32_t(tasks[i].ulRunTimeCounter);
            if (std::strcmp(tasks[i].pcTaskName, "IDLE1") == 0) idle[1] = uint32_t(tasks[i].ulRunTimeCounter);
        }
        const double dt = double(uint32_t(total) - last_total);
        if (dt > 0 && last_total != 0) {
            std::string line = "tasks:";
            for (UBaseType_t i = 0; i < n; i++) {
                if (std::strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) continue;
                uint32_t before = uint32_t(tasks[i].ulRunTimeCounter);
                for (size_t k = 0; k < seen_n; k++)
                    if (seen[k].number == tasks[i].xTaskNumber) before = seen[k].runtime;
                const double pct = 100.0 * double(uint32_t(tasks[i].ulRunTimeCounter) - before) / dt;
                if (pct < 3) continue;
                const BaseType_t core = xTaskGetCoreID(tasks[i].xHandle);
                char item[48];
                std::snprintf(item, sizeof item, " %s %.0f%% (%s)", tasks[i].pcTaskName, pct,
                              core == tskNO_AFFINITY ? "*" : (core == 0 ? "0" : "1"));
                line += item;
            }
            ESP_LOGI(TAG, "cpu: core 0 %.0f %%, core 1 %.0f %% | internal RAM free %u kB (lowest %u kB) | PSRAM free %u kB (lowest %u kB)",
                     100.0 * (1 - (idle[0] - last_idle[0]) / dt), 100.0 * (1 - (idle[1] - last_idle[1]) / dt),
                     unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                     unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024));
            ESP_LOGI(TAG, "%s", line.c_str());
            log_wifi_link();
        }
        seen_n = 0;
        for (UBaseType_t i = 0; i < n && seen_n < 48; i++) seen[seen_n++] = {tasks[i].xTaskNumber, uint32_t(tasks[i].ulRunTimeCounter)};
        last_idle[0] = idle[0], last_idle[1] = idle[1], last_total = uint32_t(total);
    }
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
    // Real-time video: no modem sleep between packets. Matter starts Wi-Fi
    // with the ESP-IDF default, WIFI_PS_MIN_MODEM (fine for a light bulb);
    // measured here at 1080p25 / 4 Mbit/s it filled the Wi-Fi send queue
    // ("sendto: No buffer space available" by the hundred, NACKs for 100+
    // packets, RTT 40 -> 750 ms). The same as CoreRTC's peer (wr_board).
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Wi-Fi power save off: %s", esp_err_to_name(ps));
    // The loop's stack in internal RAM: the stack's code paths are deep
    // (DTLS handshake), and Matter's own PSRAM settings are not ours.
    // Core 1 (Step 39b): on core 0 the loop shared the core with Wi-Fi /
    // lwIP, esp-hosted's SDIO tasks, the ISP and Matter: with three viewers
    // core 0 ran at 55-80 % (our loop 43-61 %) while core 1 idled at 1-9 %,
    // and the loop could not send what the encoder made (the pacer's queue
    // hit its 500 ms cap with the link never busy). The camera task (also
    // core 1) needs ~10 % of it.
    xTaskCreatePinnedToCore(device_task, "corertc", 16384, nullptr, 5, nullptr, 1);
    xTaskCreatePinnedToCore(report_task, "corertc_report", 4096, nullptr, 1, nullptr, 1);
}

// ---------------------------------------------------------------- the recorder's tap

void corertc_set_frame_tap(CoreRtcFrameTap tap)
{
    g_tap.fn = std::move(tap);
}

void corertc_frames_wanted(bool wanted)
{
    g_tap_wanted = wanted;
    if (g_device) g_device->loop.post([] { apply_tap(); });  // before corertc_init(): device_task applies it
}

void corertc_request_keyframe()
{
    if (!g_device) return;
    g_device->loop.post([] {
        if (g_device->bus) g_device->bus->request_keyframe();
    });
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
