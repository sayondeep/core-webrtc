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
 * E2: several viewers (up to CONFIG_EWSOL_MAX_VIEWERS). Their KVS signaling keeps one viewer id and
 * replies to whoever spoke last; our copy tells us the sender of each message
 * and sends to a given viewer (kvs_signaling_viewers.h). Each viewer has its
 * own esp_peer and task (see "viewers" below); one encoder feeds them all.
 *
 * Not yet: renewing the credentials before they expire (E4).
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"

#include "esp_peer.h"
#include "esp_peer_default.h"
#include "esp_peer_signaling.h"
#include "media_lib_adapter.h"
#include "https_client.h"   /* the credential globals and REGION */
#include "kvs_signaling_viewers.h"   /* our additions: who sent, send to whom (E2) */
#include "ewsol_camera.h"
#include "ewsol_media.h"

static const char *TAG = "ewsol_camera";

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
    unsigned refused;     /* messages from a new viewer while all slots were taken */
} s_sig;

/* ---- viewers ----
 *
 * Up to MAX_VIEWERS at once (menuconfig, default 10). Each viewer slot has
 * its own esp_peer, event queue and main-loop task, as their peer_demo runs
 * one task per peer. A slot is claimed by the first message of an unknown
 * KVS client id (a candidate can come before the offer) and freed when that
 * call ends, or 10 s after the claim if no offer came.
 *
 * Threads: the WebSocket task only claims slots and queues copies of the
 * messages; each slot's task is the only caller of its esp_peer (plus the
 * frame sends). Calling esp_peer from the WebSocket task deadlocked the answer
 * for 5 s in E1b, because the answer goes out through the same WebSocket. */

#define MAX_VIEWERS          CONFIG_EWSOL_MAX_VIEWERS   /* menuconfig; not a measured limit (E3) */
#define MAX_EARLY_CANDIDATES 16     /* per viewer, held until its offer (R5c) */
#define OFFER_WAIT_US        (10 * 1000 * 1000)
#define CLIENT_ID_MAX        96

#define SENDERS              2      /* sender tasks, one per core */
#define VIEWER_STACK         (12 * 1024)
#define MIN_FREE_PSRAM       (1024 * 1024)  /* a new peer takes ~470 kB; the rest is margin */
#define MIN_FREE_INTERNAL    (48 * 1024)    /* lowest seen at seven viewers: 94 kB */
#define SENDER_QUEUE         12     /* frames waiting per sender, about 0.5 s: more and its viewers skip to the
                                     * next keyframe. With 4, a sender at priority 4 with four viewers fell
                                     * behind on every keyframe (the largest frame) and stayed at 5 fps. */

/* One encoded frame, copied once into PSRAM and shared by every viewer that
 * sends it; the last one to finish frees it. */
typedef struct {
    atomic_int refs;
    uint32_t pts;
    int size;
    uint8_t data[];
} shared_frame_t;

static void frame_put(shared_frame_t *f)
{
    if (atomic_fetch_sub(&f->refs, 1) == 1) {
        heap_caps_free(f);
    }
}

static void want_keyframe(void);
static int pick_sender(const void *self);

typedef enum {
    EV_SDP,
    EV_CANDIDATE,
    EV_END,       /* the viewer said bye, or the signaling closed */
} peer_event_kind_t;

typedef struct {
    peer_event_kind_t kind;
    char *data;   /* SDP or candidate, a NUL-terminated copy; the slot's task frees it */
    int size;
} peer_event_t;

typedef struct {
    int index;
    /* Claimed and freed under s_table_lock. */
    bool in_use;
    char client_id[CLIENT_ID_MAX];
    int64_t claimed_us;
    /* The slot's task. */
    TaskHandle_t task;
    QueueHandle_t events;
    esp_peer_handle_t pc;
    bool started;              /* esp_peer_new_connection done for this call */
    bool had_offer;            /* an offer went into this call */
    bool resetting;            /* our own disconnect: its DISCONNECTED is not the call ending */
    volatile bool ended;       /* set by pc_on_state: the call is over */
    volatile bool sending;     /* CONNECTED .. DISCONNECTED: frames go out */
    volatile bool wait_key;    /* skip frames until a keyframe (start, or after falling behind) */
    volatile int sender;       /* the sender task (and core) that sends its frames */
    peer_event_t early[MAX_EARLY_CANDIDATES];
    int early_count;
    esp_peer_state_t state;
    /* Counters, never reset (the status line takes differences). */
    unsigned calls;
    unsigned connected_count;
    unsigned answers;
    unsigned resets;
    unsigned plis;
    unsigned early_held;
    unsigned early_dropped;
    uint32_t frames_sent;
    uint32_t send_errors;
    uint64_t bytes_sent;
    uint64_t send_us;          /* time in esp_peer_send_video, in its sender task */
    uint32_t frames_behind;    /* its sender's queue was full: skipped to the next keyframe */
    uint32_t frames_skipped;   /* frames not sent while waiting for a keyframe */
} viewer_t;

static viewer_t s_viewers[MAX_VIEWERS];
static SemaphoreHandle_t s_table_lock;
static esp_peer_signaling_ice_info_t s_ice;   /* our copy: the peers keep the pointer */
static volatile bool s_ice_ready;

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

/* ---- esp_peer callbacks (in the slot's task) ---- */

static int pc_on_state(esp_peer_state_t state, void *ctx)
{
    viewer_t *v = ctx;
    if (state == ESP_PEER_STATE_VIDEO_PLI_RECEIVED) {
        /* As esp_webrtc: no force-IDR call, so toggle the GOP. One encoder
         * for all viewers: everyone gets the keyframe. */
        v->plis++;
        want_keyframe();
        return 0;
    }
    v->state = state;
    if (!v->resetting) {
        ESP_LOGI(TAG, "viewer %d: %s", v->index, state_name(state));
    }
    if (state == ESP_PEER_STATE_CONNECTED) {
        v->connected_count++;
        v->wait_key = true;    /* its picture starts at a keyframe */
        v->sender = pick_sender(v);
        v->sending = true;
        /* Start this viewer's picture at once rather than at the next GOP. */
        want_keyframe();
    } else if (state == ESP_PEER_STATE_DISCONNECTED || state == ESP_PEER_STATE_CONNECT_FAILED) {
        v->sending = false;
        if (!v->resetting && v->had_offer) {
            v->ended = true;
        }
    }
    return 0;
}

static int pc_on_msg(esp_peer_msg_t *msg, void *ctx)
{
    viewer_t *v = ctx;
    /* Our answer (candidates inside it) goes back to this viewer only. */
    if (msg->type == ESP_PEER_MSG_TYPE_SDP) {
        v->answers++;
        ESP_LOGI(TAG, "viewer %d: answer (%d bytes of SDP)", v->index, msg->size);
    }
    return kvs_signaling_send_to(v->client_id, (esp_peer_signaling_msg_t *)msg);
}

static int pc_on_video_info(esp_peer_video_stream_info_t *info, void *ctx) { return 0; }
static int pc_on_audio_info(esp_peer_audio_stream_info_t *info, void *ctx) { return 0; }
static int pc_on_video_data(esp_peer_video_frame_t *frame, void *ctx) { return 0; }
static int pc_on_audio_data(esp_peer_audio_frame_t *frame, void *ctx) { return 0; }

/* From ewsol_media's frame task: every encoded frame to every connected viewer.
 *
 * Two-core fan-out (E2): sending to all viewers from this one task filled
 * core 1 at five viewers (7-8 ms of CPU per viewer per frame, core 0 at 18 %)
 * and slowed the camera for everyone. Now the frame is copied once and two
 * sender tasks, one per core, send it: sender k to the viewers whose index
 * is k modulo 2. Not the viewers' own tasks: esp_peer's main loop blocks at
 * times for longer than a few frames, and a viewer whose task sent its frames
 * fell behind 12 times a second (E2, first try). As in E1b, the main loop and
 * the sends run in different tasks. Measured here: the hand-off (copy and
 * queueing), not the sends. */
typedef struct {
    shared_frame_t *frame;
    uint32_t viewers;   /* bit i: send to viewer i */
} send_job_t;

static QueueHandle_t s_send_queue[SENDERS];
static TaskHandle_t s_send_task[SENDERS];
static volatile uint32_t s_send_cost_us[SENDERS];   /* one send on this sender, averaged */

/* The sender that would be least loaded with one more viewer: its viewers
 * times what one send costs there. By slot number (even, odd) the split went
 * 4 and 3 at seven viewers and the sender with four fell behind on every
 * keyframe; by count alone, core 0 still fell behind with three: it also runs
 * lwIP, Wi-Fi and the ISP, and one send took 16.5 ms there against 11.5 ms on
 * core 1 (seven viewers, senders at priority 4). */
static int pick_sender(const void *self)
{
    int count[SENDERS] = {0};
    for (int i = 0; i < MAX_VIEWERS; i++) {
        const viewer_t *o = &s_viewers[i];
        if (o != self && o->sending) {
            count[o->sender]++;
        }
    }
    int best = SENDERS - 1;   /* ties go to core 1 */
    uint64_t best_load = UINT64_MAX;
    for (int k = SENDERS - 1; k >= 0; k--) {
        uint32_t cost = s_send_cost_us[k] ? s_send_cost_us[k] : 12000;   /* no sends yet: as measured */
        uint64_t load = (uint64_t)(count[k] + 1) * cost;
        if (load < best_load) {
            best_load = load;
            best = k;
        }
    }
    return best;
}

static struct {
    uint64_t us;       /* total time in the hand-off */
    uint32_t frames;   /* frames handed to at least one viewer */
    uint32_t max_us;   /* the longest hand-off of one frame */
    uint32_t no_memory;
    int64_t last_key_request_us;
    uint32_t key_requests_held;   /* not sent: one went out less than 500 ms before */
} s_fanout;

/* A viewer's picture needs a keyframe (it joined, or fell behind). At most
 * one request per 500 ms: each one is a large frame for every viewer. */
static void want_keyframe(void)
{
    int64_t now = esp_timer_get_time();
    if (now - s_fanout.last_key_request_us < 500 * 1000) {
        s_fanout.key_requests_held++;
        return;
    }
    s_fanout.last_key_request_us = now;
    ewsol_media_request_keyframe();
}

static void on_frame(const uint8_t *data, int size, uint32_t pts, bool keyframe, void *ctx)
{
    int64_t t0 = esp_timer_get_time();
    uint32_t mask[SENDERS] = {0};
    for (int i = 0; i < MAX_VIEWERS; i++) {
        viewer_t *v = &s_viewers[i];
        if (!v->sending) {
            continue;
        }
        if (v->wait_key) {
            if (!keyframe) {
                v->frames_skipped++;
                continue;
            }
            v->wait_key = false;
        }
        mask[v->sender] |= 1u << i;
    }
    int jobs = 0;
    for (int k = 0; k < SENDERS; k++) {
        jobs += mask[k] != 0;
    }
    if (jobs == 0) {
        return;
    }
    shared_frame_t *f = heap_caps_malloc(sizeof(*f) + size, MALLOC_CAP_SPIRAM);
    if (!f) {
        s_fanout.no_memory++;
        return;
    }
    atomic_init(&f->refs, jobs);
    f->pts = pts;
    f->size = size;
    memcpy(f->data, data, size);
    for (int k = 0; k < SENDERS; k++) {
        if (!mask[k]) {
            continue;
        }
        send_job_t job = { .frame = f, .viewers = mask[k] };
        if (xQueueSend(s_send_queue[k], &job, 0) != pdTRUE) {
            /* This sender is behind (no CPU left, or a slow network): its
             * viewers skip to the next keyframe rather than see a broken
             * picture, and the camera does not wait. */
            for (int i = 0; i < MAX_VIEWERS; i++) {
                if (mask[k] & (1u << i)) {
                    s_viewers[i].frames_behind++;
                    s_viewers[i].wait_key = true;
                }
            }
            want_keyframe();
            frame_put(f);
        }
    }
    uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
    s_fanout.us += dt;
    s_fanout.frames++;
    if (dt > s_fanout.max_us) {
        s_fanout.max_us = dt;
    }
}

static void sender_task(void *arg)
{
    int k = (int)(intptr_t)arg;
    for (;;) {
        send_job_t job;
        if (xQueueReceive(s_send_queue[k], &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        for (int i = 0; i < MAX_VIEWERS; i++) {
            viewer_t *v = &s_viewers[i];
            if (!(job.viewers & (1u << i)) || !v->sending) {
                continue;
            }
            esp_peer_video_frame_t frame = {
                .pts = job.frame->pts,
                .data = job.frame->data,
                .size = job.frame->size,
            };
            int64_t t0 = esp_timer_get_time();
            if (esp_peer_send_video(v->pc, &frame) == ESP_PEER_ERR_NONE) {
                v->frames_sent++;
                v->bytes_sent += frame.size;
            } else {
                v->send_errors++;
            }
            uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
            v->send_us += dt;
            /* Moving average over about 64 sends. */
            s_send_cost_us[k] = s_send_cost_us[k] ? s_send_cost_us[k] - s_send_cost_us[k] / 64 + dt / 64 : dt;
        }
        frame_put(job.frame);
    }
}

static void event_free(viewer_t *v, peer_event_t *ev)
{
    free(ev->data);
}

/* ---- a viewer's task: the only caller of its esp_peer ---- */

static int viewer_open_peer(viewer_t *v)
{
    static esp_peer_default_cfg_t default_cfg = {
        .agent_recv_timeout = 500,
        .keep_role = true,   /* as kvs_master: we always answer */
    };
    esp_peer_cfg_t cfg = {
        .server_lists = &s_ice.server_info,
        .server_num = 1,
        .role = ESP_PEER_ROLE_CONTROLLED,   /* the KVS master answers */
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
        .ctx = v,
        .on_state = pc_on_state,
        .on_msg = pc_on_msg,
        .on_video_info = pc_on_video_info,
        .on_audio_info = pc_on_audio_info,
        .on_video_data = pc_on_video_data,
        .on_audio_data = pc_on_audio_data,
    };
    int ret = esp_peer_open(&cfg, esp_peer_get_default_impl(), &v->pc);
    if (ret != ESP_PEER_ERR_NONE) {
        ESP_LOGE(TAG, "viewer %d: esp_peer_open failed: %d", v->index, ret);
        return ret;
    }
    ESP_LOGI(TAG, "viewer %d: peer opened", v->index);
    return 0;
}

static void peer_feed(viewer_t *v, esp_peer_msg_type_t type, char *data, int size)
{
    esp_peer_msg_t msg = {
        .type = type,
        .data = (uint8_t *)data,
        .size = size,
    };
    int ret = esp_peer_send_msg(v->pc, &msg);
    if (ret != ESP_PEER_ERR_NONE) {
        ESP_LOGW(TAG, "viewer %d: esp_peer_send_msg (%s) failed: %d", v->index,
                 type == ESP_PEER_MSG_TYPE_SDP ? "SDP" : "candidate", ret);
    }
}

static void drop_early_candidates(viewer_t *v)
{
    for (int i = 0; i < v->early_count; i++) {
        free(v->early[i].data);
    }
    v->early_count = 0;
}

/* Our own disconnect, as esp_webrtc does on a bye. */
static void peer_stop(viewer_t *v)
{
    v->sending = false;
    if (v->started) {
        v->resetting = true;
        esp_peer_disconnect(v->pc);
        v->resetting = false;
    }
    v->started = false;
    v->had_offer = false;
}

/* The call is over: the slot is free for the next viewer. Its peer and task
 * stay, for the next call. */
static void viewer_release(viewer_t *v, const char *why)
{
    peer_stop(v);
    drop_early_candidates(v);
    xSemaphoreTake(s_table_lock, portMAX_DELAY);
    peer_event_t ev;
    while (xQueueReceive(v->events, &ev, 0) == pdTRUE) {
        event_free(v, &ev);
    }
    ESP_LOGI(TAG, "viewer %d (%.8s): slot free, %s", v->index, v->client_id, why);
    v->in_use = false;
    v->client_id[0] = '\0';
    v->ended = false;
    xSemaphoreGive(s_table_lock);
}

static void handle_event(viewer_t *v, peer_event_t *ev)
{
    switch (ev->kind) {
    case EV_SDP:
        if (v->had_offer) {
            /* The same viewer offers again (the app does while it waits):
             * the old attempt ends, as on a bye. */
            v->resets++;
            peer_stop(v);
            ESP_LOGI(TAG, "viewer %d: a new offer, the previous attempt dropped", v->index);
        }
        if (!v->started) {
            v->resetting = true;
            esp_peer_new_connection(v->pc);
            v->resetting = false;
            v->started = true;
            v->calls++;
        }
        v->had_offer = true;
        peer_feed(v, ESP_PEER_MSG_TYPE_SDP, ev->data, ev->size);
        if (v->early_count) {
            ESP_LOGI(TAG, "viewer %d: %d candidate(s) that came before the offer handed over", v->index,
                     v->early_count);
        }
        for (int i = 0; i < v->early_count; i++) {
            peer_feed(v, ESP_PEER_MSG_TYPE_CANDIDATE, v->early[i].data, v->early[i].size);
        }
        drop_early_candidates(v);
        break;
    case EV_CANDIDATE:
        if (!v->had_offer) {
            if (v->early_count < MAX_EARLY_CANDIDATES) {
                v->early[v->early_count++] = *ev;
                v->early_held++;
                return;  /* kept: freed when handed over */
            }
            v->early_dropped++;
            break;
        }
        peer_feed(v, ESP_PEER_MSG_TYPE_CANDIDATE, ev->data, ev->size);
        break;
    case EV_END:
        v->ended = true;
        break;
    }
    event_free(v, ev);
}

/* As their pc_task, one per viewer: the peer's main loop every 10 ms, and
 * between two runs whatever signaling brought for this viewer. */
static void viewer_task(void *arg)
{
    viewer_t *v = arg;
    if (viewer_open_peer(v) != 0) {
        /* No peer: refuse this slot's calls from now on. */
        for (;;) {
            peer_event_t ev;
            if (xQueueReceive(v->events, &ev, portMAX_DELAY) == pdTRUE) {
                event_free(v, &ev);
            }
        }
    }
    for (;;) {
        peer_event_t ev;
        if (xQueueReceive(v->events, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
            do {
                handle_event(v, &ev);
            } while (xQueueReceive(v->events, &ev, 0) == pdTRUE);
        }
        esp_peer_main_loop(v->pc);
        if (v->ended) {
            viewer_release(v, "the call ended");
        } else if (v->in_use && !v->had_offer && esp_timer_get_time() - v->claimed_us > OFFER_WAIT_US) {
            viewer_release(v, "no offer within 10 s");
        }
    }
}

/* ---- signaling callbacks (the WebSocket task): claim a slot, queue ---- */

static viewer_t *find_viewer(const char *client_id)
{
    for (int i = 0; i < MAX_VIEWERS; i++) {
        if (s_viewers[i].in_use && strcmp(s_viewers[i].client_id, client_id) == 0) {
            return &s_viewers[i];
        }
    }
    return NULL;
}

static viewer_t *claim_viewer(const char *client_id)
{
    for (int i = 0; i < MAX_VIEWERS; i++) {
        viewer_t *v = &s_viewers[i];
        if (v->in_use) {
            continue;
        }
        if (!v->events) {
            v->events = xQueueCreate(32, sizeof(peer_event_t));
            if (!v->events) {
                return NULL;
            }
        }
        if (!v->task) {
            /* A slot's first viewer opens its peer (about 470 kB of PSRAM,
             * mostly esp_peer's 400 kB send pool) and its task; later viewers
             * reuse both. Refused while memory is short, so the viewers
             * already watching keep theirs. */
            size_t psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            size_t internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            if (psram < MIN_FREE_PSRAM || internal < MIN_FREE_INTERNAL) {
                ESP_LOGW(TAG, "viewer %.8s: not enough memory for one more (PSRAM %u kB, internal %u kB free)",
                         client_id, (unsigned)(psram / 1024), (unsigned)(internal / 1024));
                return NULL;
            }
            /* Priority 18, as kvs_master's pc_task. Its stack was 25 KB, of
             * which a viewer used 7 KB through the DTLS handshake and seven
             * viewers' streaming (E2): 12 KB. In PSRAM, as internal RAM is
             * the scarcer. The cores alternate, as in their peer_demo, so one
             * viewer's DTLS handshake does not hold up the others. */
            char name[12];
            snprintf(name, sizeof(name), "viewer%d", i);
            if (xTaskCreatePinnedToCoreWithCaps(viewer_task, name, VIEWER_STACK, v, 18, &v->task, i % 2,
                                                MALLOC_CAP_SPIRAM) != pdPASS) {
                ESP_LOGE(TAG, "viewer %d: cannot start its task", i);
                v->task = NULL;
                return NULL;
            }
        }
        strlcpy(v->client_id, client_id, sizeof(v->client_id));
        v->claimed_us = esp_timer_get_time();
        v->ended = false;
        v->in_use = true;
        ESP_LOGI(TAG, "viewer %d (%.8s): slot taken", i, client_id);
        return v;
    }
    return NULL;
}

static void post(viewer_t *v, peer_event_kind_t kind, const uint8_t *data, int size)
{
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
    if (xQueueSend(v->events, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "viewer %d: queue full, message dropped", v->index);
        free(ev.data);
    }
}

static int on_ice_info(esp_peer_signaling_ice_info_t *info, void *ctx)
{
    /* The TURN user and password are secrets: only their presence is logged. */
    ESP_LOGI(TAG, "ICE servers from KVS: %s, TURN credentials %s",
             info->server_info.stun_url ? info->server_info.stun_url : "(none)",
             info->server_info.psw ? "present" : "missing");
    if (s_ice_ready) {
        /* A second call comes with renewed credentials (E4); not handled yet. */
        ESP_LOGW(TAG, "new ICE servers: ignored for now (E4)");
        return 0;
    }
    s_ice = *info;
    s_ice_ready = true;
    return 0;
}

static int on_connected(void *ctx)
{
    s_sig.connected = true;
    s_sig.connects++;
    ESP_LOGI(TAG, "listening on channel %s as master (WebSocket open #%u)", s_start.channel_name,
             s_sig.connects);
    return 0;
}

static int on_msg(esp_peer_signaling_msg_t *msg, void *ctx)
{
    const char *from = kvs_signaling_sender();
    if (!from || !s_ice_ready) {
        return 0;
    }
    peer_event_kind_t kind;
    switch (msg->type) {
    case ESP_PEER_SIGNALING_MSG_SDP:
        s_sig.offers++;
        kind = EV_SDP;
        break;
    case ESP_PEER_SIGNALING_MSG_CANDIDATE:
        s_sig.candidates++;
        kind = EV_CANDIDATE;
        break;
    case ESP_PEER_SIGNALING_MSG_BYE:
        s_sig.byes++;
        kind = EV_END;
        break;
    default:
        return 0;
    }
    xSemaphoreTake(s_table_lock, portMAX_DELAY);
    viewer_t *v = find_viewer(from);
    if (!v && kind != EV_END) {
        v = claim_viewer(from);
        if (!v) {
            s_sig.refused++;
            ESP_LOGW(TAG, "viewer %.8s: no slot for it (%d slots), message refused", from, MAX_VIEWERS);
        }
    }
    if (v) {
        if (kind == EV_SDP) {
            ESP_LOGI(TAG, "viewer %d: offer (%d bytes of SDP)", v->index, msg->size);
        }
        /* Under the lock: a slot being freed cannot get this viewer's message. */
        post(v, kind, msg->data, msg->size);
    }
    xSemaphoreGive(s_table_lock);
    return 0;
}

static int on_close(void *ctx)
{
    s_sig.connected = false;
    s_sig.closes++;
    ESP_LOGW(TAG, "the signaling WebSocket closed (#%u); their client reconnects by itself", s_sig.closes);
    /* As esp_webrtc's signal_closed: the calls end. */
    xSemaphoreTake(s_table_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_VIEWERS; i++) {
        if (s_viewers[i].in_use) {
            post(&s_viewers[i], EV_END, NULL, 0);
        }
    }
    xSemaphoreGive(s_table_lock);
    return 0;
}

/* CPU per core over the last period: the share NOT spent in IDLE0 / IDLE1
 * (FreeRTOS run-time counters), and the tasks above 3 % of a core with the
 * core they are pinned to ("*" = either). The same method as our CoreRTC
 * camera (../standalone, report_task), so the numbers compare. */
#define MAX_TASKS 64
static void report_cpu(void)
{
    static TaskStatus_t tasks[MAX_TASKS];
    static struct {
        UBaseType_t number;
        uint32_t runtime;
    } seen[MAX_TASKS];
    static int seen_n;
    static uint32_t last_idle[2], last_total;

    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(tasks, MAX_TASKS, &total);
    uint32_t idle[2] = {last_idle[0], last_idle[1]};
    for (UBaseType_t i = 0; i < n; i++) {
        if (strcmp(tasks[i].pcTaskName, "IDLE0") == 0) {
            idle[0] = (uint32_t)tasks[i].ulRunTimeCounter;
        } else if (strcmp(tasks[i].pcTaskName, "IDLE1") == 0) {
            idle[1] = (uint32_t)tasks[i].ulRunTimeCounter;
        }
    }
    double dt = (double)((uint32_t)total - last_total);
    if (dt > 0 && last_total != 0) {
        char line[640];
        int len = snprintf(line, sizeof(line), "status: tasks:");
        for (UBaseType_t i = 0; i < n; i++) {
            if (strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) {
                continue;
            }
            uint32_t before = (uint32_t)tasks[i].ulRunTimeCounter;
            for (int k = 0; k < seen_n; k++) {
                if (seen[k].number == tasks[i].xTaskNumber) {
                    before = seen[k].runtime;
                }
            }
            double pct = 100.0 * (double)((uint32_t)tasks[i].ulRunTimeCounter - before) / dt;
            if (pct < 2 || len >= (int)sizeof(line) - 40) {
                continue;
            }
            BaseType_t core = xTaskGetCoreID(tasks[i].xHandle);
            len += snprintf(line + len, sizeof(line) - len, " %s %.0f%% (%s, p%u)", tasks[i].pcTaskName, pct,
                            core == tskNO_AFFINITY ? "*" : (core == 0 ? "0" : "1"),
                            (unsigned)tasks[i].uxCurrentPriority);
        }
        ESP_LOGI(TAG, "status: cpu: core 0 %.0f %%, core 1 %.0f %% | internal RAM %u kB free (lowest %u kB) | "
                 "PSRAM %u kB free (lowest %u kB)",
                 100.0 * (1 - (idle[0] - last_idle[0]) / dt), 100.0 * (1 - (idle[1] - last_idle[1]) / dt),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                 (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024));
        ESP_LOGI(TAG, "%s", line);
    }
    seen_n = 0;
    for (UBaseType_t i = 0; i < n && seen_n < MAX_TASKS; i++) {
        seen[seen_n].number = tasks[i].xTaskNumber;
        seen[seen_n].runtime = (uint32_t)tasks[i].ulRunTimeCounter;
        seen_n++;
    }
    last_idle[0] = idle[0];
    last_idle[1] = idle[1];
    last_total = (uint32_t)total;
}

/* Status every 30 s: the console drops what is printed while nothing reads it. */
static void status_task(void *arg)
{
    ewsol_media_stats_t last = {0};
    uint32_t last_sent[MAX_VIEWERS] = {0};
    uint64_t last_bytes[MAX_VIEWERS] = {0};
    uint64_t last_send_us[MAX_VIEWERS] = {0};
    uint32_t last_fan_frames = 0;
    uint64_t last_fan_us = 0;
    int64_t last_us = esp_timer_get_time();
    report_cpu();   /* the first reading: the next ones are differences */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ewsol_media_stats_t now;
        ewsol_media_get_stats(&now);
        int64_t now_us = esp_timer_get_time();
        double secs = (now_us - last_us) / 1e6;
        int in_use = 0, sending = 0;
        for (int i = 0; i < MAX_VIEWERS; i++) {
            in_use += s_viewers[i].in_use;
            sending += s_viewers[i].sending;
        }
        ESP_LOGI(TAG, "status: WebSocket %s, opened %u, closed %u; offers %u, candidates %u, byes %u, refused %u; "
                 "camera %.1f fps, %.2f Mbit/s, %u keyframes; viewers %d, sending to %d",
                 s_sig.connected ? "open" : "CLOSED", s_sig.connects, s_sig.closes, s_sig.offers,
                 s_sig.candidates, s_sig.byes, s_sig.refused, (now.frames - last.frames) / secs,
                 (now.bytes - last.bytes) * 8 / secs / 1e6, (unsigned)(now.keyframes - last.keyframes), in_use,
                 sending);
        for (int i = 0; i < MAX_VIEWERS; i++) {
            viewer_t *v = &s_viewers[i];
            uint32_t sent = v->frames_sent;
            uint64_t bytes = v->bytes_sent;
            uint64_t sus = v->send_us;
            if (v->in_use || sent != last_sent[i]) {
                uint32_t d = sent - last_sent[i];
                ESP_LOGI(TAG, "status: viewer %d (%.8s) %s: sent %.1f fps, %.2f Mbit/s, %.1f ms per send (sender %d), "
                         "%u send errors, behind %u, skipped %u; calls %u, connected %u, answers %u, resets %u, "
                         "PLIs %u, early candidates %u held %u dropped; stack %u B free",
                         i, v->in_use ? v->client_id : "-", state_name(v->state), d / secs,
                         (bytes - last_bytes[i]) * 8 / secs / 1e6, d ? (sus - last_send_us[i]) / 1000.0 / d : 0.0,
                         v->sender, (unsigned)v->send_errors, (unsigned)v->frames_behind, (unsigned)v->frames_skipped,
                         v->calls, v->connected_count, v->answers, v->resets, v->plis, v->early_held,
                         v->early_dropped, v->task ? (unsigned)uxTaskGetStackHighWaterMark(v->task) : 0);
            }
            last_sent[i] = sent;
            last_bytes[i] = bytes;
            last_send_us[i] = sus;
        }
        uint32_t fan_frames = s_fanout.frames - last_fan_frames;
        uint64_t fan_us = s_fanout.us - last_fan_us;
        ESP_LOGI(TAG, "status: hand-off: %.2f ms per frame to all viewers (copy + queue; longest %.1f ms), "
                 "%u frames lost for memory, %u keyframe requests held back; one send %.1f, %.1f ms; sender stacks %u, %u B free",
                 fan_frames ? fan_us / 1000.0 / fan_frames : 0.0, s_fanout.max_us / 1000.0,
                 (unsigned)s_fanout.no_memory, (unsigned)s_fanout.key_requests_held,
                 s_send_cost_us[0] / 1000.0, s_send_cost_us[1] / 1000.0,
                 s_send_task[0] ? (unsigned)uxTaskGetStackHighWaterMark(s_send_task[0]) : 0,
                 s_send_task[1] ? (unsigned)uxTaskGetStackHighWaterMark(s_send_task[1]) : 0);
        last_fan_frames = s_fanout.frames;
        last_fan_us = s_fanout.us;
        s_fanout.max_us = 0;
        report_cpu();
        last = now;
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
    /* Their start gives up on the first failure (one HTTPS timeout at boot
     * left the camera off the channel until a reboot): retry, as our CoreRTC
     * camera does, with a growing pause. */
    int ret;
    int64_t t0;
    for (int attempt = 1;; attempt++) {
        /* The ICE server strings belong to the signaling instance; a failed
         * one frees them, so forget what an earlier attempt handed over. */
        s_ice_ready = false;
        t0 = esp_log_timestamp();
        ret = esp_peer_signaling_start(&cfg, esp_signaling_get_kvs_impl(), &s_sig.handle);
        if (ret == 0) {
            break;
        }
        int wait_s = attempt * 5 < 60 ? attempt * 5 : 60;
        ESP_LOGE(TAG, "KVS signaling did not start (attempt %d): %d; again in %d s", attempt, ret, wait_s);
        vTaskDelay(pdMS_TO_TICKS(wait_s * 1000));
    }
    {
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

    s_table_lock = xSemaphoreCreateMutex();
    for (int i = 0; i < MAX_VIEWERS; i++) {
        s_viewers[i].index = i;
    }
    for (int k = 0; k < SENDERS; k++) {
        /* Priority 4: under the camera (capture, encoder and the frame
         * task run at 5), so sending never slows the camera; at 17 the
         * camera fell from 23.4 to 18.5 fps at six viewers with neither
         * core full. Under the viewers' main loops (18) too, so ICE and
         * DTLS keep their timing. Stacks in PSRAM, as the viewers'. */
        char name[8];
        snprintf(name, sizeof(name), "send%d", k);
        s_send_queue[k] = xQueueCreate(SENDER_QUEUE, sizeof(send_job_t));
        if (!s_send_queue[k] ||
            xTaskCreatePinnedToCoreWithCaps(sender_task, name, 8192, (void *)(intptr_t)k, 4, &s_send_task[k], k,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            ESP_LOGE(TAG, "cannot start sender %d", k);
        }
    }
    ewsol_media_set_frame_cb(on_frame, NULL);

    /* Mains-powered camera: no Wi-Fi modem sleep (as in ../standalone). */
    esp_wifi_set_ps(WIFI_PS_NONE);

    /* TLS to AWS runs deep: a 16 KB stack in internal RAM, on core 0. */
    if (xTaskCreatePinnedToCore(signaling_task, "ewsol_sig", 16384, NULL, 5, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the signaling task");
    }
    xTaskCreatePinnedToCore(status_task, "ewsol_status", 6144, NULL, 1, NULL, 0);
}
