/* The camera the esp-webrtc-solution way (Step E1b): board manager + esp_capture. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t frames;     /* encoded frames taken from the capture sink */
    uint32_t keyframes;  /* of them, IDR frames */
    uint32_t keyframe_requests;
    uint64_t bytes;
} ewsol_media_stats_t;

/* Called from the frame task for every encoded frame (Annex B), before the
 * frame goes back to the sink. */
typedef void (*ewsol_media_frame_cb_t)(const uint8_t *data, int size, uint32_t pts, bool keyframe, void *ctx);

/* Brings up the camera and starts H.264 capture. Returns 0 on success. */
int ewsol_media_start(int width, int height, int fps, uint32_t bitrate);

void ewsol_media_get_stats(ewsol_media_stats_t *out);

void ewsol_media_set_frame_cb(ewsol_media_frame_cb_t cb, void *ctx);

/* A keyframe as soon as possible (a viewer's PLI): esp_webrtc's GOP toggle. */
void ewsol_media_request_keyframe(void);

#ifdef __cplusplus
}
#endif
