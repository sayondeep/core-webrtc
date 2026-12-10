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
 * E1b: one esp_peer answers the viewer and sends the video from ewsol_media
 * (their esp_capture path). The calls follow their esp_webrtc glue
 * (components/esp_webrtc/src/esp_webrtc.c) and kvs_master's settings:
 * the peer opens when signaling hands over the ICE servers, a new connection
 * starts when the WebSocket opens, SDP and candidates go straight into
 * esp_peer, its answer goes straight back, frames are sent from CONNECTED to
 * DISCONNECTED, and a PLI toggles the encoder's GOP for a keyframe.
 * Differences: the board has no microphone, so the audio section is accepted
 * (Opus, send-only) and nothing is sent (kvs_master sends Opus; rejecting it
 * breaks the connection, see peer_open); esp_peer is
 * driven from pc_task only, with signaling queued to it; candidates that come
 * before their offer are held until it arrives.
 *
 * Not yet: several viewers (E2), renewing the credentials before they expire (E4).
 */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_peer.h"
#include "esp_peer_default.h"
#include "esp_peer_signaling.h"
#include "media_lib_adapter.h"
#include "https_client.h"   /* the credential globals and REGION */
#include "ewsol_camera.h"
#include "ewsol_media.h"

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

/* What the signaling callbacks hand to pc_task. esp_peer is driven from that
 * one task only: calling it from the WebSocket task as well (even under a
 * lock) blocked the answer for 5 s, because pc_task sends the answer through
 * the WebSocket while the WebSocket task holds its own lock to call us. */
typedef enum {
    EV_SDP,
    EV_CANDIDATE,
    EV_BYE,
    EV_SIGNALING_UP,
    EV_SIGNALING_DOWN,
} peer_event_kind_t;

typedef struct {
    peer_event_kind_t kind;
    char *data;   /* SDP or candidate, a NUL-terminated copy; pc_task frees it */
    int size;
} peer_event_t;

/* Candidates that come before their offer (KVS does not keep the order, see
 * R5c): held, then handed over right after the offer. */
#define MAX_EARLY_CANDIDATES 16

/* The one peer connection (E2 makes it several). */
static struct {
    esp_peer_handle_t pc;
    esp_peer_signaling_ice_info_t ice;  /* our copy: the peer keeps the pointer */
    QueueHandle_t events;
    volatile bool sending;              /* CONNECTED .. DISCONNECTED: frames go out */
    bool had_offer;                     /* an offer already went into this connection */
    peer_event_t early[MAX_EARLY_CANDIDATES];
    int early_count;
    esp_peer_state_t state;
    unsigned connected_count;
    unsigned resets;                    /* new offer on a used connection */
    unsigned early_held;
    unsigned early_dropped;
    unsigned plis;
    unsigned answers;
    uint32_t frames_sent;
    uint32_t send_errors;
    uint64_t bytes_sent;
} s_peer;

static const char *state_name(esp_peer_state_t s)
{
    switch (s) {
    case ESP_PEER_STATE_CLOSED: return "closed";
    case ESP_PEER_STATE_DISCONNECTED: return "disconnected";
    case ESP_PEER_STATE_NEW_CONNECTION: return "new connection";
    case ESP_PEER_STATE_CANDIDATE_GATHERING: return "gathering candidates";
    case ESP_PEER_STATE_PAIRING: return "pairing";
    case ESP_PEER_STATE_PAIRED: return "paired";
    case ESP_PEER_STATE_CONNECTING: return "connecting (DTLS)";
    case ESP_PEER_STATE_CONNECTED: return "connected";
    case ESP_PEER_STATE_CONNECT_FAILED: return "connect failed";
    case ESP_PEER_STATE_VIDEO_PLI_RECEIVED: return "PLI";
    default: return "other";
    }
}

/* ---- esp_peer callbacks ---- */

static int pc_on_state(esp_peer_state_t state, void *ctx)
{
    if (state == ESP_PEER_STATE_VIDEO_PLI_RECEIVED) {
        /* As esp_webrtc: no force-IDR call, so toggle the GOP. */
        s_peer.plis++;
        ewsol_media_request_keyframe();
        return 0;
    }
    s_peer.state = state;
    ESP_LOGI(TAG, "peer: %s (%d)", state_name(state), state);
    if (state == ESP_PEER_STATE_CONNECTED) {
        s_peer.connected_count++;
        s_peer.sending = true;
        /* Start the picture at once rather than at the next GOP (up to 2 s). */
        ewsol_media_request_keyframe();
    } else if (state == ESP_PEER_STATE_DISCONNECTED || state == ESP_PEER_STATE_CONNECT_FAILED) {
        s_peer.sending = false;
    }
    return 0;
}

static int pc_on_msg(esp_peer_msg_t *msg, void *ctx)
{
    /* Our answer (candidates inside it) goes back through KVS to the viewer
     * that sent the last message. */
    if (msg->type == ESP_PEER_MSG_TYPE_SDP) {
        s_peer.answers++;
        ESP_LOGI(TAG, "answer %u to the viewer (%d bytes of SDP)", s_peer.answers, msg->size);
    }
    return esp_peer_signaling_send_msg(s_sig.handle, (esp_peer_signaling_msg_t *)msg);
}

static int pc_on_video_info(esp_peer_video_stream_info_t *info, void *ctx) { return 0; }
static int pc_on_audio_info(esp_peer_audio_stream_info_t *info, void *ctx) { return 0; }
static int pc_on_video_data(esp_peer_video_frame_t *frame, void *ctx) { return 0; }
static int pc_on_audio_data(esp_peer_audio_frame_t *frame, void *ctx) { return 0; }

/* From ewsol_media's frame task, every encoded frame. */
static void on_frame(const uint8_t *data, int size, uint32_t pts, bool keyframe, void *ctx)
{
    if (!s_peer.sending) {
        return;
    }
    esp_peer_video_frame_t frame = {
        .pts = pts,
        .data = (uint8_t *)data,
        .size = size,
    };
    if (esp_peer_send_video(s_peer.pc, &frame) == ESP_PEER_ERR_NONE) {
        s_peer.frames_sent++;
        s_peer.bytes_sent += size;
    } else {
        s_peer.send_errors++;
    }
}

/* ---- pc_task: the only caller of esp_peer (besides on_frame's send) ---- */

static void peer_feed(esp_peer_msg_type_t type, char *data, int size)
{
    esp_peer_msg_t msg = {
        .type = type,
        .data = (uint8_t *)data,
        .size = size,
    };
    int ret = esp_peer_send_msg(s_peer.pc, &msg);
    if (ret != ESP_PEER_ERR_NONE) {
        ESP_LOGW(TAG, "esp_peer_send_msg (%s) failed: %d", type == ESP_PEER_MSG_TYPE_SDP ? "SDP" : "candidate",
                 ret);
    }
}

static void drop_early_candidates(void)
{
    for (int i = 0; i < s_peer.early_count; i++) {
        free(s_peer.early[i].data);
    }
    s_peer.early_count = 0;
}

/* As esp_webrtc on BYE: stop sending, disconnect, start a fresh connection.
 * KVS viewers rarely send a bye, so we also do this when an offer arrives on
 * a connection that already had one (the app offers again while it waits). */
static void peer_reset(const char *why)
{
    s_peer.sending = false;
    esp_peer_disconnect(s_peer.pc);
    esp_peer_new_connection(s_peer.pc);
    s_peer.had_offer = false;
    ESP_LOGI(TAG, "peer reset: %s", why);
}

static void handle_event(peer_event_t *ev)
{
    switch (ev->kind) {
    case EV_SDP:
        if (s_peer.had_offer) {
            s_peer.resets++;
            peer_reset("a new offer on a used connection");
        }
        s_peer.had_offer = true;
        peer_feed(ESP_PEER_MSG_TYPE_SDP, ev->data, ev->size);
        if (s_peer.early_count) {
            ESP_LOGI(TAG, "%d candidate(s) that came before the offer handed over", s_peer.early_count);
        }
        for (int i = 0; i < s_peer.early_count; i++) {
            peer_feed(ESP_PEER_MSG_TYPE_CANDIDATE, s_peer.early[i].data, s_peer.early[i].size);
        }
        drop_early_candidates();
        break;
    case EV_CANDIDATE:
        if (!s_peer.had_offer) {
            if (s_peer.early_count < MAX_EARLY_CANDIDATES) {
                s_peer.early[s_peer.early_count++] = *ev;
                s_peer.early_held++;
                return;  /* kept: freed when handed over */
            }
            s_peer.early_dropped++;
            break;
        }
        peer_feed(ESP_PEER_MSG_TYPE_CANDIDATE, ev->data, ev->size);
        break;
    case EV_BYE:
        peer_reset("the viewer said bye");
        drop_early_candidates();
        break;
    case EV_SIGNALING_UP:
        esp_peer_new_connection(s_peer.pc);
        break;
    case EV_SIGNALING_DOWN:
        /* As esp_webrtc's signal_closed. */
        s_peer.sending = false;
        esp_peer_disconnect(s_peer.pc);
        s_peer.had_offer = false;
        drop_early_candidates();
        break;
    }
    free(ev->data);
}

/* As their pc_task: the peer's main loop every 10 ms, and between two runs
 * whatever signaling brought. */
static void pc_task(void *arg)
{
    for (;;) {
        peer_event_t ev;
        if (xQueueReceive(s_peer.events, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
            do {
                handle_event(&ev);
            } while (xQueueReceive(s_peer.events, &ev, 0) == pdTRUE);
        }
        esp_peer_main_loop(s_peer.pc);
    }
}

static int peer_open(void)
{
    static esp_peer_default_cfg_t default_cfg = {
        .agent_recv_timeout = 500,
        .keep_role = true,   /* as kvs_master: we always answer */
    };
    esp_peer_cfg_t cfg = {
        .server_lists = &s_peer.ice.server_info,
        .server_num = 1,
        .role = s_peer.ice.is_initiator ? ESP_PEER_ROLE_CONTROLLING : ESP_PEER_ROLE_CONTROLLED,
        /* The audio section must be accepted, though the board has no
         * microphone and sends no audio. With audio_dir NONE, esp_peer answers
         * the app's audio with port 0 but keeps its mid (0) first in the BUNDLE
         * group; the RainMaker app then answered none of 330 connectivity
         * checks in 3 offers. Accepted (Opus, send-only, nothing sent), the app
         * connected in 0.7 s and played 1080p at 23.7 fps (E1b, 2026-12-11). */
        .audio_info = {
            .codec = ESP_PEER_AUDIO_CODEC_OPUS,
            .sample_rate = 48000,
            .channel = 2,
        },
        .video_info = {
            .codec = ESP_PEER_VIDEO_CODEC_H264,
            .width = 1920,
            .height = 1080,
            .fps = 25,
        },
        .audio_dir = ESP_PEER_MEDIA_DIR_SEND_ONLY,   /* see audio_info */
        .video_dir = ESP_PEER_MEDIA_DIR_SEND_ONLY,
        .extra_cfg = &default_cfg,
        .extra_size = sizeof(default_cfg),
        .on_state = pc_on_state,
        .on_msg = pc_on_msg,
        .on_video_info = pc_on_video_info,
        .on_audio_info = pc_on_audio_info,
        .on_video_data = pc_on_video_data,
        .on_audio_data = pc_on_audio_data,
    };
    s_peer.events = xQueueCreate(32, sizeof(peer_event_t));
    if (!s_peer.events) {
        return -1;
    }
    int ret = esp_peer_open(&cfg, esp_peer_get_default_impl(), &s_peer.pc);
    if (ret != ESP_PEER_ERR_NONE) {
        ESP_LOGE(TAG, "esp_peer_open failed: %d", ret);
        return ret;
    }
    ewsol_media_set_frame_cb(on_frame, NULL);
    /* kvs_master's pc_task: 25 KB, priority 18, core 1. */
    if (xTaskCreatePinnedToCore(pc_task, "pc_task", 25 * 1024, NULL, 18, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "cannot start pc_task");
        return -1;
    }
    ESP_LOGI(TAG, "peer opened: H.264 1080p25 send-only, audio accepted but silent, %s",
             cfg.role == ESP_PEER_ROLE_CONTROLLED ? "ICE controlled" : "ICE controlling");
    return 0;
}

/* ---- signaling callbacks (the WebSocket task): only queue for pc_task ---- */

static void post(peer_event_kind_t kind, const uint8_t *data, int size)
{
    if (!s_peer.events) {
        ESP_LOGW(TAG, "signaling message before the peer is open: dropped");
        return;
    }
    peer_event_t ev = { .kind = kind };
    if (data) {
        ev.data = malloc(size + 1);
        if (!ev.data) {
            ESP_LOGE(TAG, "out of memory for a signaling message");
            return;
        }
        memcpy(ev.data, data, size);
        ev.data[size] = '\0';
        ev.size = size;
    }
    if (xQueueSend(s_peer.events, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "peer queue full: message dropped");
        free(ev.data);
    }
}

static int on_ice_info(esp_peer_signaling_ice_info_t *info, void *ctx)
{
    /* The TURN user and password are secrets: only their presence is logged. */
    ESP_LOGI(TAG, "ICE servers from KVS: %s, TURN credentials %s, we are %s",
             info->server_info.stun_url ? info->server_info.stun_url : "(none)",
             info->server_info.psw ? "present" : "missing",
             info->is_initiator ? "the initiator" : "the answerer");
    if (s_peer.pc) {
        /* A second call comes with renewed credentials (E4); not handled yet. */
        ESP_LOGW(TAG, "new ICE servers for an open peer: ignored for now (E4)");
        return 0;
    }
    s_peer.ice = *info;
    return peer_open();
}

static int on_connected(void *ctx)
{
    s_sig.connected = true;
    s_sig.connects++;
    ESP_LOGI(TAG, "listening on channel %s as master (WebSocket open #%u)", s_start.channel_name,
             s_sig.connects);
    post(EV_SIGNALING_UP, NULL, 0);
    return 0;
}

static int on_msg(esp_peer_signaling_msg_t *msg, void *ctx)
{
    switch (msg->type) {
    case ESP_PEER_SIGNALING_MSG_SDP:
        s_sig.offers++;
        ESP_LOGI(TAG, "offer %u from a viewer (%d bytes of SDP)", s_sig.offers, msg->size);
        post(EV_SDP, msg->data, msg->size);
        break;
    case ESP_PEER_SIGNALING_MSG_CANDIDATE:
        s_sig.candidates++;
        post(EV_CANDIDATE, msg->data, msg->size);
        break;
    case ESP_PEER_SIGNALING_MSG_BYE:
        s_sig.byes++;
        post(EV_BYE, NULL, 0);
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
    post(EV_SIGNALING_DOWN, NULL, 0);
    return 0;
}

/* One line every 30 s: the console drops what is printed while nothing reads it. */
static void status_task(void *arg)
{
    ewsol_media_stats_t last = {0};
    uint32_t last_sent = 0;
    uint64_t last_sent_bytes = 0;
    int64_t last_us = esp_timer_get_time();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ewsol_media_stats_t now;
        ewsol_media_get_stats(&now);
        uint32_t sent = s_peer.frames_sent;
        uint64_t sent_bytes = s_peer.bytes_sent;
        int64_t now_us = esp_timer_get_time();
        double secs = (now_us - last_us) / 1e6;
        ESP_LOGI(TAG, "status: WebSocket %s, opened %u, closed %u; offers %u, candidates %u, byes %u; "
                 "camera %.1f fps, %.2f Mbit/s, %u keyframes",
                 s_sig.connected ? "open" : "CLOSED", s_sig.connects, s_sig.closes, s_sig.offers,
                 s_sig.candidates, s_sig.byes, (now.frames - last.frames) / secs,
                 (now.bytes - last.bytes) * 8 / secs / 1e6, (unsigned)(now.keyframes - last.keyframes));
        ESP_LOGI(TAG, "status: peer %s, connected %u times, answers %u, resets %u, early candidates %u "
                 "held %u dropped; sent %.1f fps, %.2f Mbit/s, %u send errors; %u PLIs",
                 state_name(s_peer.state), s_peer.connected_count, s_peer.answers, s_peer.resets,
                 s_peer.early_held, s_peer.early_dropped, (sent - last_sent) / secs,
                 (sent_bytes - last_sent_bytes) * 8 / secs / 1e6, (unsigned)s_peer.send_errors, s_peer.plis);
        last = now;
        last_sent = sent;
        last_sent_bytes = sent_bytes;
        last_us = now_us;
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
    /* First, as in kvs_master's app_main: esp_peer allocates, locks and
     * starts threads through media_lib, which does nothing until its OS
     * adapter is registered (esp_peer_open then fails with NO_MEM). */
    media_lib_add_default_adapter();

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

    /* The camera the esp-webrtc-solution way (E1b-1): 1080p25 H.264 at 4 Mbit/s,
     * the same settings as our camera and the KVS SDK build. */
    if (ewsol_media_start(1920, 1080, 25, 4000000) != 0) {
        ESP_LOGE(TAG, "the camera did not start");
    }

    /* Mains-powered camera: no Wi-Fi modem sleep (as in ../standalone). */
    esp_wifi_set_ps(WIFI_PS_NONE);

    /* TLS to AWS runs deep: a 16 KB stack in internal RAM, on core 0. */
    if (xTaskCreatePinnedToCore(signaling_task, "ewsol_sig", 16384, NULL, 5, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the signaling task");
    }
    xTaskCreatePinnedToCore(status_task, "ewsol_status", 3072, NULL, 1, NULL, 0);
}
