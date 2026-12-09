/*
 * CoreRTC: the RainMaker camera's own stack (see corertc_camera.h).
 *
 * The two PARTS of pc/parts.h, each in its own task with its own event loop:
 *
 *   SIGNALING part   task "corertc_sig", core 0      STREAMING part   task "corertc", core 1
 *   the KVS control plane (R3c: HTTPS)               pc::LocalStreamer: SDP, ICE, DTLS,
 *   the channel's WebSocket (R4b: TLS)               SRTP, RTP (and the camera, R5b)
 *   kvs::MasterSignaling: viewers <-> sessions
 *                         ---- pc::Message, posted to the other loop ---->
 *                         <---------------------------------------------
 *
 * Why two loops: this camera has no recorder, so core 0 has room (in the Matter
 * camera it carries Matter and the Push AV uploads), and a TLS handshake to AWS
 * (a reconnect, new TURN servers every few minutes) costs tens of milliseconds
 * of CPU: on the media loop that would be video standing still. The parts only
 * exchange messages (Step 17), so the hop between them is one post() each way.
 * RainMaker's task only hands over what we need.
 */

#include "corertc_camera.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "aws/roots.h"
#include "core/loop.h"
#include "kvs/control_plane.h"
#include "kvs/master_signaling.h"
#include "kvs/signaling_channel.h"
#include "pc/local_streamer.h"

namespace {

const char *TAG = "corertc";

// What RainMaker handed over, copied: its strings live only during the callback.
struct Start {
    std::string channel_name;
    std::string region;
    wr::aws::Credentials credentials;
    uint32_t valid_seconds = 0;
};

// One per camera, alive as long as the tasks. Each half is touched only by its
// own task; what crosses is a copied pc::Message inside a post().
struct Camera {
    Start start;

    // ---- the signaling part (task "corertc_sig", core 0)
    wr::EventLoop sig_loop;
    wr::kvs::Channel channel;                               // from the control plane (R3c)
    std::unique_ptr<wr::kvs::ControlPlane> control;
    std::unique_ptr<wr::kvs::SignalingChannel> signaling;  // the open WebSocket (R4b)
    wr::kvs::MasterSignaling master;                       // KVS viewers <-> our sessions (R5a)
    int64_t opened_ms = 0;

    // ---- the streaming part (task "corertc", core 1)
    wr::EventLoop media_loop;
    std::unique_ptr<wr::pc::LocalStreamer> streamer;

    void wire();
    void join();
    void listen();
    void on_message(const wr::kvs::Incoming &m);
    void start_streamer();
};

// The lines of an SDP that say what is negotiated (the whole text is 1-5 kB).
void log_sdp_outline(const std::string &sdp)
{
    static const char *const keep[] = {"m=",          "a=group:",    "a=mid:",      "a=sendonly", "a=recvonly", "a=sendrecv",
                                       "a=inactive",  "a=setup:",    "a=rtpmap:",   "a=fmtp:",    "a=ice-options:",
                                       "a=candidate:"};
    for (size_t at = 0; at < sdp.size();) {
        size_t end = sdp.find('\n', at);
        if (end == std::string::npos) end = sdp.size();
        std::string line = sdp.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        for (const char *k : keep) {
            if (line.compare(0, std::strlen(k), k) == 0) {
                ESP_LOGI(TAG, "    %s", line.c_str());
                break;
            }
        }
        at = end + 1;
    }
}

// The hop between the parts: each message is copied and handed to the other
// part's loop. pc::connect() (pc/parts.h) with a thread boundary in the middle.
void Camera::wire()
{
    master.on_log = [](const std::string &line) { ESP_LOGI(TAG, "signaling: %s", line.c_str()); };
    master.send_text = [this](const std::string &text) { return signaling && signaling->send(text); };
    master.on_message = [this](const wr::pc::Message &m) {  // on the signaling loop
        media_loop.post([this, m] { streamer->handle(m); });
    };
}

// Step R3c: the three control-plane calls.
void Camera::join()
{
    wr::kvs::ControlPlane::Config config;
    config.region = start.region;
    config.channel_name = start.channel_name;
    config.credentials = start.credentials;
    config.trust_roots.push_back(wr::aws::amazon_root_ca1());
    config.log = [](const std::string &line) { ESP_LOGI(TAG, "%s", line.c_str()); };

    control = std::make_unique<wr::kvs::ControlPlane>(sig_loop, config);
    const int64_t t0 = wr::EventLoop::now_ms();
    ESP_LOGI(TAG, "KVS signaling: joining channel %s in %s (credentials valid for %u s)", config.channel_name.c_str(),
             config.region.c_str(), (unsigned)start.valid_seconds);
    control->start([this, t0](bool ok, const wr::kvs::Channel &c, const std::string &error) {
        const long long ms = (long long)(wr::EventLoop::now_ms() - t0);
        if (!ok) {
            ESP_LOGE(TAG, "KVS signaling: failed after %lld ms: %s", ms, error.c_str());
            return;
        }
        channel = c;
        ESP_LOGI(TAG, "KVS signaling: ready in %lld ms: %u TURN server(s), WebSocket %s", ms,
                 (unsigned)channel.ice_servers.size(), channel.wss_endpoint.c_str());

        // The streamer cannot know the ICE servers itself: they come through
        // signaling (pc::MessageType::IceServers). KVS's STUN server tells the
        // camera its public address (a "srflx" candidate): with it a viewer on
        // another network can reach us through most home routers. The TURN
        // servers (relays, for the routers where that fails) wait for Step 48.
        wr::pc::Message servers;
        servers.type = wr::pc::MessageType::IceServers;
        servers.stun_servers.push_back({"stun.kinesisvideo." + start.region + ".amazonaws.com", 443});
        media_loop.post([this, servers] { streamer->handle(servers); });
        listen();
    });
}

// Step R4b: the channel's WebSocket, as master. From here on the service
// delivers every viewer's messages to us.
void Camera::listen()
{
    wr::kvs::SignalingChannel::Config config;
    config.wss_endpoint = channel.wss_endpoint;
    config.channel_arn = channel.arn;
    config.region = start.region;
    config.credentials = start.credentials;
    config.trust_roots.push_back(wr::aws::amazon_root_ca1());

    wr::kvs::SignalingChannel::Events ev;
    const int64_t t0 = wr::EventLoop::now_ms();
    ev.on_open = [this, t0] {
        opened_ms = wr::EventLoop::now_ms();
        ESP_LOGI(TAG, "KVS signaling: listening on the channel as master (WebSocket open in %lld ms). "
                      "Open live view in the app.", (long long)(opened_ms - t0));
    };
    ev.on_message = [this](const wr::kvs::Incoming &m) { on_message(m); };
    ev.on_bad_message = [](const std::string &why) { ESP_LOGW(TAG, "KVS signaling: unreadable message: %s", why.c_str()); };
    ev.on_closed = [this](const std::string &why) {
        ESP_LOGW(TAG, "KVS signaling: the WebSocket closed after %lld s: %s. Again in 5 s.",
                 opened_ms ? (long long)((wr::EventLoop::now_ms() - opened_ms) / 1000) : 0LL, why.c_str());
        opened_ms = 0;
        // Sessions that are streaming go on: media never passed through here.
        // A new connection needs a newly signed URL: a new object, made from a
        // timer (never from inside the old one's own callback). R6 adds renewing
        // the credentials, which expire after an hour.
        sig_loop.add_timer(5000, [this] { listen(); });
    };
    signaling = std::make_unique<wr::kvs::SignalingChannel>(sig_loop, config, ev);
    signaling->open();
}

// What arrives on the channel. Offers and candidates go to the streamer through
// `master` (R5a); the service's own notices are logged.
void Camera::on_message(const wr::kvs::Incoming &m)
{
    using Type = wr::kvs::Incoming::Type;
    switch (m.type) {
    case Type::offer:
        ESP_LOGI(TAG, "KVS signaling: SDP_OFFER from viewer \"%s\", %u bytes:", m.sender.c_str(), (unsigned)m.sdp.size());
        log_sdp_outline(m.sdp);
        master.handle(m);
        break;
    case Type::candidate:
        ESP_LOGI(TAG, "KVS signaling: ICE_CANDIDATE from \"%s\": %s", m.sender.c_str(),
                 m.candidate.empty() ? "(end of candidates)" : m.candidate.c_str());
        master.handle(m);
        break;
    case Type::status:  // the service's verdict on something we sent
        ESP_LOGW(TAG, "KVS signaling: STATUS_RESPONSE for \"%s\": %s %s: %s", m.correlation_id.c_str(),
                 m.status_code.c_str(), m.error_type.c_str(), m.description.c_str());
        break;
    default:
        ESP_LOGI(TAG, "KVS signaling: %s from \"%s\" (%u payload bytes)", m.type_name.c_str(), m.sender.c_str(),
                 (unsigned)m.payload.size());
        break;
    }
}

// The streaming part. R5a: it negotiates and connects (ICE, DTLS) but has no
// camera yet, so no picture is sent: R5b adds the frame source.
void Camera::start_streamer()
{
    wr::pc::Configuration config;
    config.media.push_back(wr::pc::camera_video_capability());
    // ACCEPT the viewer's audio section, send nothing on it (until Step 42), as
    // in esp32/matter_camera: SmartThings' player froze after 3 frames when the
    // audio section was rejected, and the KVS SDK on this board (no microphone)
    // always answers audio too. Opus, send only, the video's stream and CNAME.
    {
        wr::sdp::MediaCapability audio;
        audio.kind = "audio";
        audio.can_send = true;
        audio.can_recv = false;
        wr::sdp::Codec opus;
        opus.payload_type = 111;
        opus.name = "opus";
        opus.clock_rate = 48000;
        opus.channels = 2;
        opus.fmtp = "minptime=10;useinbandfec=1";
        audio.codecs.push_back(opus);
        uint8_t r[4];
        esp_fill_random(r, sizeof r);
        audio.ssrc = uint32_t(r[0]) << 24 | uint32_t(r[1]) << 16 | uint32_t(r[2]) << 8 | r[3];
        audio.cname = config.media[0].cname;
        audio.msid = "wr-stream wr-audio";
        config.media.push_back(audio);
    }
    streamer = std::make_unique<wr::pc::LocalStreamer>(media_loop, config);
    streamer->on_log = [](const std::string &s) { std::printf("   %s\n", s.c_str()); };
    streamer->on_message = [this](const wr::pc::Message &m) {  // on the media loop
        if (m.type == wr::pc::MessageType::Answer) {
            ESP_LOGI(TAG, "#%u our answer, %u bytes:", unsigned(m.session), (unsigned)m.sdp.size());
            log_sdp_outline(m.sdp);
        } else if (m.type == wr::pc::MessageType::Candidate) {
            ESP_LOGI(TAG, "#%u our candidate: %s", unsigned(m.session), m.candidate.candidate.c_str());
        } else if (m.type == wr::pc::MessageType::Bye) {
            ESP_LOGI(TAG, "#%u ended by the streamer: %s", unsigned(m.session), wr::pc::reason_name(m.reason));
        }
        sig_loop.post([this, m] { master.send(m); });
    };
    streamer->on_ice_connection_state = [](wr::pc::SessionId id, wr::ice::State st) {
        ESP_LOGI(TAG, "#%u ICE %s", unsigned(id), wr::ice::state_name(st));
    };
    streamer->on_connection_state = [](wr::pc::SessionId id, wr::pc::ConnectionState st) {
        ESP_LOGI(TAG, "#%u connection %s", unsigned(id), wr::pc::state_name(st));
    };
}

void signaling_task(void *arg)
{
    Camera *camera = static_cast<Camera *>(arg);
    camera->join();
    camera->sig_loop.run();  // forever
    vTaskDelete(nullptr);
}

void media_task(void *arg)
{
    Camera *camera = static_cast<Camera *>(arg);
    camera->start_streamer();
    ESP_LOGI(TAG, "streamer ready (no camera yet: R5b), up to %u viewers", (unsigned)camera->streamer->max_sessions());
    camera->media_loop.run();  // forever; messages posted before this point are waiting in it
    vTaskDelete(nullptr);
}

}  // namespace

extern "C" void corertc_camera_start(const rmaker_camera_kvs_info_t *info)
{
    Camera *camera = new Camera;  // large members: on the heap
    camera->start.channel_name = info->channel_name;
    camera->start.region = info->region;
    camera->start.credentials.access_key_id = info->access_key;
    camera->start.credentials.secret_access_key = info->secret_key;
    camera->start.credentials.session_token = info->session_token;
    camera->start.valid_seconds = info->valid_seconds;
    camera->wire();

    // Real-time video: no modem sleep between packets. RainMaker starts Wi-Fi
    // with the ESP-IDF default, WIFI_PS_MIN_MODEM (the C5 logs "pm start, type: 1"):
    // the radio sleeps between beacons, about 100 ms apart. Measured in the
    // Matter camera at 1080p25 / 4 Mbit/s: the send queue filled ("No buffer
    // space available" by the hundred) and the RTT went from 40 to 750 ms.
    // A mains-powered camera has no reason to sleep.
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Wi-Fi power save off: %s", esp_err_to_name(ps));

    // Both stacks in internal RAM: TLS (RSA verification) and DTLS run deep,
    // and a PSRAM stack must never meet a flash write. The streamer first: the
    // signaling part posts to it as soon as the control plane answers.
    //   core 1: the streamer alone (the media path is the bottleneck: Step 39b)
    //   core 0: signaling, beside Wi-Fi, lwIP and RainMaker (no recorder here)
    if (xTaskCreatePinnedToCore(media_task, "corertc", 16384, camera, 5, nullptr, 1) != pdPASS ||
        xTaskCreatePinnedToCore(signaling_task, "corertc_sig", 16384, camera, 5, nullptr, 0) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the corertc tasks");
    }
}
