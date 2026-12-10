/*
 * The camera the esp-webrtc-solution way (Step E1b), as in its
 * solutions/kvs_master/main/media_sys.c and board.c:
 *   esp_board_manager brings up the SC2336 on MIPI-CSI from the board
 *   description (components/esp32_p4_c5_core_board) -> /dev/video0;
 *   esp_capture reads it through a V4L2 source and encodes H.264 with the
 *   P4's hardware encoder (esp_video_enc_register_default) -> a capture sink.
 * Video only: this board has no microphone.
 *
 * Each encoded frame goes to one callback (E1b-2: esp_peer_send_video), then
 * back to the sink. A keyframe request uses esp_webrtc's workaround (toggle the
 * encoder's GOP between 2 x fps and 2 x fps - 1).
 */
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_board_manager_includes.h"
#include "esp_capture.h"
#include "esp_capture_sink.h"
#include "esp_capture_advance.h"   /* esp_capture_sink_get_element_by_tag */
#include "impl/esp_capture_video_v4l2_src.h"   /* not esp_capture_defaults.h: it pulls in the audio side (esp_codec_dev) */
#include "esp_video_enc_default.h"

#include "ewsol_media.h"

static const char *TAG = "ewsol_media";

static struct {
    esp_capture_video_src_if_t *vid_src;
    esp_capture_handle_t capture;
    esp_capture_sink_handle_t sink;
    ewsol_media_stats_t stats;
    ewsol_media_frame_cb_t on_frame;
    void *on_frame_ctx;
    uint8_t default_gop;
    uint8_t last_gop;
} s_media;

/* In gmf_video, declared by esp_webrtc.c the same way (no public header). */
esp_gmf_err_t esp_gmf_video_enc_set_gop(esp_gmf_element_handle_t handle, uint32_t gop);

static bool is_keyframe(const uint8_t *d, int n)
{
    /* Annex B: look for an IDR slice (NAL type 5) after a start code. */
    for (int i = 0; i + 3 < n; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            uint8_t type = d[i + 3] & 0x1f;
            if (type == 5) {
                return true;
            }
            if (type == 1) {
                return false;  /* a non-IDR slice: not a keyframe */
            }
            i += 2;
        }
    }
    return false;
}

static void frame_task(void *arg)
{
    for (;;) {
        esp_capture_stream_frame_t frame = {.stream_type = ESP_CAPTURE_STREAM_TYPE_VIDEO};
        if (esp_capture_sink_acquire_frame(s_media.sink, &frame, false) != ESP_CAPTURE_ERR_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        bool key = is_keyframe(frame.data, frame.size);
        s_media.stats.frames++;
        s_media.stats.bytes += frame.size;
        if (key) {
            s_media.stats.keyframes++;
        }
        if (s_media.on_frame) {
            s_media.on_frame(frame.data, frame.size, frame.pts, key, s_media.on_frame_ctx);
        }
        esp_capture_sink_release_frame(s_media.sink, &frame);
    }
}

void ewsol_media_set_frame_cb(ewsol_media_frame_cb_t cb, void *ctx)
{
    s_media.on_frame_ctx = ctx;
    s_media.on_frame = cb;
}

void ewsol_media_request_keyframe(void)
{
    esp_gmf_element_handle_t vid_enc = NULL;
    esp_capture_sink_get_element_by_tag(s_media.sink, ESP_CAPTURE_STREAM_TYPE_VIDEO, "vid_enc", &vid_enc);
    if (vid_enc) {
        uint8_t gop = (s_media.last_gop == s_media.default_gop) ? s_media.default_gop - 1 : s_media.default_gop;
        esp_gmf_video_enc_set_gop(vid_enc, gop);
        s_media.last_gop = gop;
        s_media.stats.keyframe_requests++;
    }
}

int ewsol_media_start(int width, int height, int fps, uint32_t bitrate)
{
    esp_err_t err = esp_board_device_init(ESP_BOARD_DEVICE_NAME_CAMERA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "camera device: %s", esp_err_to_name(err));
        return -1;
    }
    dev_camera_handle_t *camera = NULL;
    if (esp_board_device_get_handle(ESP_BOARD_DEVICE_NAME_CAMERA, (void **)&camera) != ESP_OK || !camera) {
        ESP_LOGE(TAG, "no camera handle");
        return -1;
    }
    esp_video_enc_register_default();

    /* kvs_master uses 2 buffers: 12.6 fps of 25 here. The header recommends 4-8. */
    esp_capture_video_v4l2_src_cfg_t v4l2 = {.buf_count = 4};
    strncpy(v4l2.dev_name, camera->dev_path, sizeof(v4l2.dev_name) - 1);
    s_media.vid_src = esp_capture_new_video_v4l2_src(&v4l2);
    if (!s_media.vid_src) {
        ESP_LOGE(TAG, "no V4L2 source for %s", camera->dev_path);
        return -1;
    }
    esp_capture_cfg_t cfg = {
        .sync_mode = ESP_CAPTURE_SYNC_MODE_NONE,  /* no audio to follow */
        .video_src = s_media.vid_src,
    };
    if (esp_capture_open(&cfg, &s_media.capture) != ESP_CAPTURE_ERR_OK) {
        ESP_LOGE(TAG, "esp_capture_open failed");
        return -1;
    }
    esp_capture_sink_cfg_t sink_cfg = {
        .video_info = {
            .format_id = ESP_CAPTURE_FMT_ID_H264,
            .width = width,
            .height = height,
            .fps = fps,
        },
    };
    if (esp_capture_sink_setup(s_media.capture, 0, &sink_cfg, &s_media.sink) != ESP_CAPTURE_ERR_OK) {
        ESP_LOGE(TAG, "sink setup failed");
        return -1;
    }
    esp_capture_sink_set_bitrate(s_media.sink, ESP_CAPTURE_STREAM_TYPE_VIDEO, bitrate);
    esp_capture_sink_enable(s_media.sink, ESP_CAPTURE_RUN_MODE_ALWAYS);
    if (esp_capture_start(s_media.capture) != ESP_CAPTURE_ERR_OK) {
        ESP_LOGE(TAG, "esp_capture_start failed");
        return -1;
    }
    ESP_LOGI(TAG, "camera %s: H.264 %dx%d at %d fps, %u kbit/s (esp_capture)", camera->dev_path, width, height, fps,
             (unsigned)(bitrate / 1000));
    s_media.default_gop = s_media.last_gop = fps * 2;
    /* The frame task calls esp_peer_send_video: 8 KB, as their pc_send task. */
    xTaskCreatePinnedToCore(frame_task, "ewsol_frames", 8192, NULL, 5, NULL, 1);
    return 0;
}

void ewsol_media_get_stats(ewsol_media_stats_t *out)
{
    *out = s_media.stats;
}
