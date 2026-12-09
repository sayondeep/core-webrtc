/*
 * CoreRTC: the RainMaker camera's own stack (see corertc_camera.h).
 *
 * Everything of ours runs on one event loop in one task ("corertc"): the KVS
 * control-plane calls (R3c), the channel's WebSocket (R4b), and the peer
 * connections (R5) later. RainMaker's task only hands over what we need.
 */

#include "corertc_camera.h"

#include <esp_log.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <memory>
#include <string>

#include "aws/roots.h"
#include "core/loop.h"
#include "kvs/control_plane.h"
#include "kvs/signaling_channel.h"

namespace {

const char *TAG = "corertc";

// What RainMaker handed over, copied: its strings live only during the callback.
struct Start {
    std::string channel_name;
    std::string region;
    wr::aws::Credentials credentials;
    uint32_t valid_seconds = 0;
};

// Everything our loop owns. One per camera, alive as long as the task.
struct Camera {
    wr::EventLoop loop;
    Start start;
    wr::kvs::Channel channel;                             // from the control plane (R3c)
    std::unique_ptr<wr::kvs::ControlPlane> control;
    std::unique_ptr<wr::kvs::SignalingChannel> signaling;  // the open WebSocket (R4b)
    int64_t opened_ms = 0;

    void join();
    void listen();
    void on_message(const wr::kvs::Incoming &m);
};

// A long text, one log line per line of it (a log line is limited; an SDP is ~2-5 kB).
void log_lines(const std::string &text)
{
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        ESP_LOGI(TAG, "    %s", line.c_str());
        at = end + 1;
    }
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

    control = std::make_unique<wr::kvs::ControlPlane>(loop, config);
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
        ESP_LOGI(TAG, "KVS signaling: ready in %lld ms", ms);
        ESP_LOGI(TAG, "  channel ARN  %s", channel.arn.c_str());
        ESP_LOGI(TAG, "  WebSocket    %s", channel.wss_endpoint.c_str());
        ESP_LOGI(TAG, "  HTTPS        %s", channel.https_endpoint.c_str());
        for (size_t i = 0; i < channel.ice_servers.size(); i++) {
            const wr::kvs::IceServer &s = channel.ice_servers[i];
            // The URIs and lifetime only: the username and password are credentials.
            ESP_LOGI(TAG, "  TURN server %u (valid %d s, with a username and password):", (unsigned)(i + 1),
                     s.ttl_seconds);
            for (const std::string &uri : s.uris) ESP_LOGI(TAG, "    %s", uri.c_str());
        }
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
        // A new connection needs a newly signed URL: a new object, made from a
        // timer (never from inside the old one's own callback). R6 adds renewing
        // the credentials, which expire after an hour.
        loop.add_timer(5000, [this] { listen(); });
    };
    signaling = std::make_unique<wr::kvs::SignalingChannel>(loop, config, ev);
    signaling->open();
}

// What viewers send. R4b only shows it; R5 hands it to the peer connection.
void Camera::on_message(const wr::kvs::Incoming &m)
{
    using Type = wr::kvs::Incoming::Type;
    switch (m.type) {
    case Type::offer:
        ESP_LOGI(TAG, "KVS signaling: SDP_OFFER from viewer \"%s\", %u bytes of SDP:", m.sender.c_str(),
                 (unsigned)m.sdp.size());
        log_lines(m.sdp);
        break;
    case Type::candidate:
        ESP_LOGI(TAG, "KVS signaling: ICE_CANDIDATE from \"%s\" (mid %s, m-line %d): %s", m.sender.c_str(),
                 m.sdp_mid.c_str(), m.sdp_mline_index, m.candidate.empty() ? "(end of candidates)" : m.candidate.c_str());
        break;
    case Type::status:
        ESP_LOGI(TAG, "KVS signaling: STATUS_RESPONSE %s %s: %s", m.status_code.c_str(), m.error_type.c_str(),
                 m.description.c_str());
        break;
    default:
        ESP_LOGI(TAG, "KVS signaling: %s from \"%s\" (%u payload bytes)", m.type_name.c_str(), m.sender.c_str(),
                 (unsigned)m.payload.size());
        break;
    }
}

void corertc_task(void *arg)
{
    Start *start = static_cast<Start *>(arg);
    Camera *camera = new Camera;  // large members: on the heap, not this task's stack
    camera->start = *start;
    delete start;
    camera->join();
    camera->loop.run();  // forever
    vTaskDelete(nullptr);
}

}  // namespace

extern "C" void corertc_camera_start(const rmaker_camera_kvs_info_t *info)
{
    Start *start = new Start;
    start->channel_name = info->channel_name;
    start->region = info->region;
    start->credentials.access_key_id = info->access_key;
    start->credentials.secret_access_key = info->secret_key;
    start->credentials.session_token = info->session_token;
    start->valid_seconds = info->valid_seconds;
    // Real-time video: no modem sleep between packets. RainMaker starts Wi-Fi
    // with the ESP-IDF default, WIFI_PS_MIN_MODEM (the C5 logs "pm start, type: 1"):
    // the radio sleeps between beacons, about 100 ms apart. Measured in the
    // Matter camera at 1080p25 / 4 Mbit/s: the send queue filled ("No buffer
    // space available" by the hundred) and the RTT went from 40 to 750 ms.
    // A mains-powered camera has no reason to sleep.
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Wi-Fi power save off: %s", esp_err_to_name(ps));

    // The loop's stack in internal RAM (as esp32/matter_camera's "corertc"): TLS
    // with RSA verification runs deep, and a PSRAM stack must never meet a flash
    // write. Core 1: core 0 has Wi-Fi, lwIP and RainMaker.
    if (xTaskCreatePinnedToCore(corertc_task, "corertc", 16384, start, 5, nullptr, 1) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the corertc task");
        delete start;
    }
}
