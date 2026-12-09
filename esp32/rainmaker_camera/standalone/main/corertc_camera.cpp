/*
 * CoreRTC: the RainMaker camera's own stack (see corertc_camera.h).
 *
 * Everything of ours runs on one event loop in one task ("corertc"): the KVS
 * control-plane calls now, the channel's WebSocket (R4) and the peer
 * connections (R5) later. RainMaker's task only hands over what we need.
 */

#include "corertc_camera.h"

#include <esp_log.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <string>

#include "aws/roots.h"
#include "core/loop.h"
#include "kvs/control_plane.h"

namespace {

const char *TAG = "corertc";

// What RainMaker handed over, copied: its strings live only during the callback.
struct Start {
    std::string channel_name;
    std::string region;
    wr::aws::Credentials credentials;
    uint32_t valid_seconds = 0;
};

void corertc_task(void *arg)
{
    Start *start = static_cast<Start *>(arg);
    wr::EventLoop loop;

    wr::kvs::ControlPlane::Config config;
    config.region = start->region;
    config.channel_name = start->channel_name;
    config.credentials = start->credentials;
    config.trust_roots.push_back(wr::aws::amazon_root_ca1());
    config.log = [](const std::string &line) { ESP_LOGI(TAG, "%s", line.c_str()); };

    wr::kvs::ControlPlane control(loop, config);
    const int64_t t0 = wr::EventLoop::now_ms();
    ESP_LOGI(TAG, "KVS signaling: joining channel %s in %s (credentials valid for %u s)", config.channel_name.c_str(),
             config.region.c_str(), (unsigned)start->valid_seconds);
    control.start([t0](bool ok, const wr::kvs::Channel &channel, const std::string &error) {
        const long long ms = (long long)(wr::EventLoop::now_ms() - t0);
        if (!ok) {
            ESP_LOGE(TAG, "KVS signaling: failed after %lld ms: %s", ms, error.c_str());
            return;
        }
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
    });
    delete start;  // copied into config
    loop.run();    // forever: R4 adds the WebSocket here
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
