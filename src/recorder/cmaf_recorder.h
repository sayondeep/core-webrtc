/* cmaf_recorder.h — Steps C1.20b, C1.22: the CMAF recorder from C.
 *
 * Frames in, CMAF uploads out (DASH-IF Live Media Ingest: Interface-1 CMAF,
 * Interface-2 DASH or HLS) over HTTPS — TLS 1.3, HTTP/2 — to a publishing
 * point. No WebRTC, no Matter in here: a profile (e.g. Matter's, from
 * examples/matter_push_av/matter_profile.h) can be passed in `profile`.
 *
 *   cmr_config c = {0};
 *   c.url = "https://ingest.example.com/cam1/";
 *   c.ca_pem = root_pem;                      // who may sign the server's certificate
 *   c.cert_pem = cert_pem; c.key_pem = key_pem;   // ours (or c.psa_key_id)
 *   c.interface = CMR_DASH; c.segment_ms = 2000;
 *   c.on_event = my_events; c.ctx = me;
 *   char why[200];
 *   cmr_recorder* r = cmr_create(&c, why, sizeof why);
 *   int video = cmr_add_video_track(r, "video", 30000, 4000000);
 *   cmr_start(r);
 *   ... from the encoder's thread, every frame (Annex B, as the encoder made it):
 *   cmr_push_frame(r, video, data, size, capture_us, is_keyframe);
 *   ...
 *   cmr_stop(r, 10000);   // last segment, closing manifests, uploads done (or 10 s)
 *   cmr_destroy(r);
 *
 * CLIPS: by default one recording from cmr_start() to cmr_stop() (continuous). With
 * c.triggered = 1 nothing is recorded until cmr_begin_clip(r, length_ms): the recorder
 * calls c.on_keyframe_needed (ask your encoder for an IDR now) and the clip begins at
 * that keyframe; cmr_extend_clip() changes its length, cmr_end_clip() ends it. Between
 * clips cmr_push_frame() takes nothing (cheap). When to begin a clip is your logic.
 *
 * THREADS: the recorder has its own thread. cmr_push_frame() may be called from
 * any thread and never blocks on the network (it copies the frame). Events are
 * called from the recorder's thread: return quickly.
 */

#ifndef CMAF_RECORDER_H
#define CMAF_RECORDER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cmr_recorder cmr_recorder;

enum { CMR_CMAF = 0, CMR_DASH = 1, CMR_HLS = 2 }; /* DASH-IF Interface-1, Interface-2 DASH, Interface-2 HLS */

enum {
  CMR_EVENT_CLIP_STARTED, /* a clip began at a keyframe; count: its number; text: the keyframe's delay */
  CMR_EVENT_CLIP_ENDED,   /* count: its number; text: why (its length, ended, stopped ...) */
  CMR_EVENT_CONNECTION, /* text: "connected", "waiting: why ..." */
  CMR_EVENT_UPLOADED,   /* path, status, attempt: every answer of the receiver */
  CMR_EVENT_LOST,       /* path, text: a segment given up — the recording goes on */
  CMR_EVENT_DROPPED,    /* count, text: frames not recorded (the queue was full) */
  CMR_EVENT_PROBLEM,    /* text: not fatal (a gap in time, drift) */
  CMR_EVENT_FAILED,     /* text: the recording cannot go on */
  CMR_EVENT_STOPPED     /* after cmr_stop(); text: what was left unfinished, if anything */
};

typedef struct {
  int type;           /* CMR_EVENT_... */
  const char* path;   /* "" if none; valid during the call only */
  int status;
  int attempt;
  uint64_t count;
  const char* text;   /* "" if none; valid during the call only */
} cmr_event;

typedef struct {
  const char* url;        /* https://host[:port]/publishing/point/ (http:// only for tests) */
  const char* ca_pem;     /* the roots the server's certificate must lead to (PEM) */
  const char* cert_pem;   /* optional: our certificate, then its intermediates (PEM) */
  const char* key_pem;    /* our private key (PEM) — or: */
  uint32_t psa_key_id;    /* a PSA key (never leaves PSA); 0: none */
  int interface;          /* CMR_CMAF, CMR_DASH, CMR_HLS (generic profile) */
  uint32_t segment_ms;    /* 0: 2000 */
  uint32_t chunk_ms;      /* 0: whole segments */
  size_t frame_queue_bytes;  /* 0: 4 MB */
  size_t resend_budget;      /* 0: 3 MB */
  int core;               /* the recorder's thread on this core; -1: any. A zeroed config means
                             core 0 — on the ESP32-P4 the right one (core 1 runs camera and live) */
  const void* profile;    /* NULL: generic; otherwise a profile's own object (e.g. cmr_matter_profile()) */
  int triggered;          /* 0: one clip from start to stop; 1: clips by cmr_begin_clip() */
  int clip_folders;       /* generic profile: each clip in "clip_N/" below the publishing point */
  void (*on_keyframe_needed)(void* ctx);  /* a clip wants a keyframe now (recorder's thread) */
  int64_t (*utc_now_ms)(void* ctx);  /* NULL: the system clock */
  void (*on_event)(void* ctx, const cmr_event* event);
  void* ctx;
} cmr_config;

/* NULL on failure, with why in `error` (if given). */
cmr_recorder* cmr_create(const cmr_config* config, char* error, size_t error_size);
/* Before cmr_start(). Returns the track's number, or -1. fps_milli: frames per 1000 s. */
int cmr_add_video_track(cmr_recorder* r, const char* name, uint32_t fps_milli, uint32_t bitrate);
/* 0 or -1. The recording begins with the first keyframe of track 0. */
int cmr_start(cmr_recorder* r);
/* Any thread. 0: taken; -1: not (not started, stopped, or dropped: see the events). */
int cmr_push_frame(cmr_recorder* r, int track, const uint8_t* annex_b, size_t size, int64_t capture_us, int keyframe);
/* Any thread. A clip of length_ms (-1: until cmr_end_clip()), from the next keyframe; during a
 * clip, it goes on until at least length_ms from now. 0, or -1 if not started. */
int cmr_begin_clip(cmr_recorder* r, int64_t length_ms);
/* Any thread. The clip's length from its first keyframe (-1: none). */
void cmr_extend_clip(cmr_recorder* r, int64_t length_ms);
/* Any thread. The clip ends now. */
void cmr_end_clip(cmr_recorder* r);
/* Any thread (C1.23b). Stop NOW (Matter: SetTransportStatus Inactive): no last segment; queued
 * uploads dropped, those in progress cancelled (RST_STREAM); the closing manifests name only the
 * segments the receiver accepted. CMR_EVENT_CLIP_ENDED: "aborted: N segments kept, M uploads
 * cancelled". cmr_begin_clip() starts again afterwards. */
void cmr_abort_clip(cmr_recorder* r);
/* Any thread. At most this many bits per second upload (0: no limit) — e.g. while live view needs
 * the link. Below the video bitrate the oldest segments go and are replaced by filler. */
void cmr_set_upload_rate(cmr_recorder* r, uint64_t bits_per_second);
/* The clip (if any) ends, then the uploads — at most wait_ms. 0 when stopped in time. */
int cmr_stop(cmr_recorder* r, uint32_t wait_ms);
void cmr_destroy(cmr_recorder* r);

#ifdef __cplusplus
}
#endif

#endif /* CMAF_RECORDER_H */
