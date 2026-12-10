/*
 * The RainMaker camera on esp-webrtc-solution: Step E1a.
 *
 * esp-webrtc-solution's KVS signaling (components/esp_webrtc/impl/kvs_signaling)
 * takes its AWS credentials and channel name from menuconfig. Here they come
 * from RainMaker at run time instead: the component keeps them in four global
 * pointers (aws_access_key_id, aws_secret_access_key, aws_session_token in
 * https_client.c, channel_name in kvs_signaling.c), which we point at our
 * copies before starting it. The region stays a build-time setting
 * (CONFIG_KVS_AWS_REGION): we check that RainMaker's matches it.
 *
 * Not yet: renewing the credentials before they expire (E2), the peer
 * connection and the video (E1b), several viewers (E4).
 */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_peer_signaling.h"
#include "https_client.h"   /* the credential globals and REGION */
#include "ewsol_camera.h"

static const char *TAG = "ewsol_camera";

/* In kvs_signaling.c, with no header declaring them. */
extern const char *channel_name;
const esp_peer_signaling_impl_t *esp_signaling_get_kvs_impl(void);

/* Our copies of RainMaker's values: the component keeps only pointers. */
static struct {
    char *channel_name;
    char *access_key;
    char *secret_key;
    char *session_token;
    uint32_t valid_seconds;
} s_start;

static struct {
    esp_peer_signaling_handle_t handle;
    volatile bool connected;  /* the WebSocket is open (on_connected .. on_close) */
    unsigned connects;    /* times the WebSocket opened (their client reconnects by itself) */
    unsigned closes;      /* times it closed */
    unsigned offers;      /* SDP offers received */
    unsigned candidates;  /* ICE candidates received */
    unsigned byes;
} s_sig;

static int on_ice_info(esp_peer_signaling_ice_info_t *info, void *ctx)
{
    /* The TURN user and password are secrets: only their presence is logged. */
    ESP_LOGI(TAG, "ICE servers from KVS: %s, TURN credentials %s, we are %s",
             info->server_info.stun_url ? info->server_info.stun_url : "(none)",
             info->server_info.psw ? "present" : "missing",
             info->is_initiator ? "the initiator" : "the answerer");
    return 0;
}

static int on_connected(void *ctx)
{
    s_sig.connected = true;
    s_sig.connects++;
    ESP_LOGI(TAG, "E1a: listening on channel %s as master (WebSocket open #%u)", s_start.channel_name,
             s_sig.connects);
    return 0;
}

static int on_msg(esp_peer_signaling_msg_t *msg, void *ctx)
{
    switch (msg->type) {
    case ESP_PEER_SIGNALING_MSG_SDP:
        s_sig.offers++;
        ESP_LOGI(TAG, "offer %u from a viewer (%d bytes of SDP); no peer connection yet (E1b)",
                 s_sig.offers, msg->size);
        break;
    case ESP_PEER_SIGNALING_MSG_CANDIDATE:
        s_sig.candidates++;
        ESP_LOGD(TAG, "candidate %u", s_sig.candidates);
        break;
    case ESP_PEER_SIGNALING_MSG_BYE:
        s_sig.byes++;
        ESP_LOGI(TAG, "viewer said bye");
        break;
    default:
        break;
    }
    return 0;
}

static int on_close(void *ctx)
{
    s_sig.connected = false;
    s_sig.closes++;
    ESP_LOGW(TAG, "the signaling WebSocket closed (#%u); their client reconnects by itself", s_sig.closes);
    return 0;
}

/* One line every 30 s: the console drops what is printed while nothing reads it. */
static void status_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ESP_LOGI(TAG, "status: WebSocket %s, opened %u, closed %u; offers %u, candidates %u, byes %u",
                 s_sig.connected ? "open" : "CLOSED", s_sig.connects, s_sig.closes, s_sig.offers,
                 s_sig.candidates, s_sig.byes);
    }
}

static void signaling_task(void *arg)
{
    /* Their component logs the TURN password, the signed WebSocket URL (with the
     * session token in it) and every message at INFO: keep its tags to warnings. */
    esp_log_level_set("Signal", ESP_LOG_WARN);
    esp_log_level_set("HTTPS_CLIENT", ESP_LOG_WARN);

    aws_access_key_id = s_start.access_key;
    aws_secret_access_key = s_start.secret_key;
    aws_session_token = s_start.session_token;
    channel_name = s_start.channel_name;

    esp_peer_signaling_cfg_t cfg = {
        .on_ice_info = on_ice_info,
        .on_connected = on_connected,
        .on_msg = on_msg,
        .on_close = on_close,
        .signal_url = "kvs",   /* unused by the KVS signaling, but must not be NULL */
    };
    int64_t t0 = esp_log_timestamp();
    int ret = esp_peer_signaling_start(&cfg, esp_signaling_get_kvs_impl(), &s_sig.handle);
    if (ret != 0) {
        ESP_LOGE(TAG, "KVS signaling did not start: %d", ret);
    } else {
        ESP_LOGI(TAG, "KVS signaling started in %lld ms (control plane, ICE servers, WebSocket opening)",
                 (long long)(esp_log_timestamp() - t0));
        /* The secrets are printed only while starting (the TURN password, the
         * signed URL). From here "Signal" logs WebSocket events and messages
         * (who sent what, SDP): useful, and not secret. */
        esp_log_level_set("Signal", ESP_LOG_INFO);
    }
    vTaskDelete(NULL);
}

void ewsol_camera_start(const rmaker_camera_kvs_info_t *info)
{
    if (strcmp(info->region, CONFIG_KVS_AWS_REGION) != 0) {
        ESP_LOGE(TAG, "RainMaker's region is %s but this build signs for %s (CONFIG_KVS_AWS_REGION)",
                 info->region, CONFIG_KVS_AWS_REGION);
        return;
    }
    s_start.channel_name = strdup(info->channel_name);
    s_start.access_key = strdup(info->access_key);
    s_start.secret_key = strdup(info->secret_key);
    s_start.session_token = strdup(info->session_token);
    s_start.valid_seconds = info->valid_seconds;
    if (!s_start.channel_name || !s_start.access_key || !s_start.secret_key || !s_start.session_token) {
        ESP_LOGE(TAG, "out of memory for the credentials");
        return;
    }
    ESP_LOGI(TAG, "E1a: channel %s in %s, credentials valid for %u s", s_start.channel_name, info->region,
             (unsigned)s_start.valid_seconds);

    /* Mains-powered camera: no Wi-Fi modem sleep (as in ../standalone). */
    esp_wifi_set_ps(WIFI_PS_NONE);

    /* TLS to AWS runs deep: a 16 KB stack in internal RAM, on core 0. */
    if (xTaskCreatePinnedToCore(signaling_task, "ewsol_sig", 16384, NULL, 5, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the signaling task");
    }
    xTaskCreatePinnedToCore(status_task, "ewsol_status", 3072, NULL, 1, NULL, 0);
}
