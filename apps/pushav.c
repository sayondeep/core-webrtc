/* pushav — Step C1.20b: record an .h264 file to a publishing point, in plain C,
 * through the recorder's C interface (src/recorder/cmaf_recorder.h) only.
 *
 *   ./build-cmaf/pushav <in.h264> <url> [--interface cmaf|dash|hls] [--segment-ms N] [--chunk-ms N]
 *                       [--fps F] [--seconds S] [--speed X] [--ca root.pem] [--cert chain.pem]
 *                       [--key key.pem | --psa-key ID --psa-dir DIR] [--matter] [--reference-server]
 *                       [--triggered --clip START:LENGTH ... [--clip-folders]] [--upload-rate BPS]
 *                       [--abort-at S ...]
 *
 * The file is played as a camera: frame i is "captured" at i/fps s and pushed at
 * that time (--speed 4: four times as fast; capture times stay those of the clip).
 * The clip repeats until --seconds. --matter: Matter's Push AV profile (sessions,
 * names) instead of the generic DASH-IF one; --reference-server: every adaptation to
 * the connectedhomeip push_av_server — a certification tool, not a production server —
 * (its older HLS playlist rule, no resending after errors); never for production.
 *
 * --triggered (C1.22): nothing is recorded until a clip; --clip 2:3 begins one at 2 s of the
 * clip's time, 3 s long (repeatable; LENGTH -1: until the end). The recorder asks for a
 * keyframe — a file cannot make one, so each clip begins at the file's next keyframe.
 * --clip-folders: generic profile, each clip in clip_N/.
 * --abort-at 5 (C1.23b): at 5 s of the clip's time the recording stops NOW, as Matter's
 * SetTransportStatus Inactive asks (cmr_abort_clip): uploads cancelled, closing manifests naming
 * only what arrived. Repeatable; a --clip after it starts again.
 *
 * Linked: the recorder library and, for --matter, the Matter adapter (Matter's
 * rules only) — no Matter SDK, no WebRTC. Tooling over the product's interface. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "recorder/cmaf_recorder.h"

/* From the Matter adapter (examples/matter_push_av/matter_profile.h) — C linkage. */
const void* cmr_matter_profile(int interface, uint32_t segment_ms, uint32_t chunk_ms, int reference_server);
void cmr_matter_profile_free(const void* profile);

typedef struct {
  size_t start, size;
  int keyframe;
} frame_t;

static int64_t now_us(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static double t0;
static double since(void) { return (double)now_us() / 1e6 - t0; }

static char* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  char* data = malloc((size_t)n + 1);
  if (data && fread(data, 1, (size_t)n, f) != (size_t)n) {
    free(data);
    data = NULL;
  }
  fclose(f);
  if (data) data[n] = 0;
  if (size) *size = (size_t)n;
  return data;
}

/* The next start code (00 00 01, or 00 00 00 01) at or after `at`; its first byte's offset, or `size`. */
static size_t next_start(const uint8_t* d, size_t size, size_t at, size_t* code_len) {
  for (size_t i = at; i + 3 <= size; i++) {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
      *code_len = 3;
      if (i > at && d[i - 1] == 0) return *code_len = 4, i - 1;
      return i;
    }
  }
  *code_len = 0;
  return size;
}

/* Annex B → access units: a new one begins at an AUD, at SPS/PPS/SEI after a picture, or at a
 * slice whose first_mb_in_slice is 0 (its first bit, ue(v) "1") after a picture. */
static size_t split_frames(const uint8_t* d, size_t size, frame_t** out) {
  size_t cap = 256, n = 0, len = 0;
  frame_t* frames = malloc(cap * sizeof *frames);
  size_t at = next_start(d, size, 0, &len);
  int have_picture = 0;
  size_t frame_start = at;
  int key = 0;
  while (at < size) {
    size_t next_len = 0;
    const size_t nal = at + len;
    const size_t next = next_start(d, size, nal, &next_len);
    const int type = nal < size ? d[nal] & 0x1f : 0;
    const int slice = type == 1 || type == 5;
    const int begins = type == 9 || ((type == 6 || type == 7 || type == 8) && have_picture) ||
                       (slice && have_picture && nal + 1 < size && (d[nal + 1] & 0x80));
    if (begins && at > frame_start) {
      if (n == cap) frames = realloc(frames, (cap *= 2) * sizeof *frames);
      frames[n++] = (frame_t){frame_start, at - frame_start, key};
      frame_start = at;
      have_picture = 0;
      key = 0;
    }
    if (slice) have_picture = 1;
    if (type == 5) key = 1;
    at = next;
    len = next_len;
  }
  if (have_picture) {
    if (n == cap) frames = realloc(frames, (cap + 1) * sizeof *frames);
    frames[n++] = (frame_t){frame_start, size - frame_start, key};
  }
  *out = frames;
  return n;
}

static int failed = 0, stopped = 0;
static uint64_t lost = 0, dropped = 0;

static void on_event(void* ctx, const cmr_event* e) {
  (void)ctx;
  switch (e->type) {
    case CMR_EVENT_CLIP_STARTED: printf("%7.3f s  clip %llu started (%s)\n", since(), (unsigned long long)e->count, e->text); break;
    case CMR_EVENT_CLIP_ENDED: printf("%7.3f s  clip %llu ended: %s\n", since(), (unsigned long long)e->count, e->text); break;
    case CMR_EVENT_CONNECTION: printf("%7.3f s  %s\n", since(), e->text); break;
    case CMR_EVENT_UPLOADED:
      if (e->status < 200 || e->status > 299 || e->attempt > 1)
        printf("%7.3f s    %d %s (attempt %d)\n", since(), e->status, e->path, e->attempt);
      else
        printf("%7.3f s    %d %s\n", since(), e->status, e->path);
      break;
    case CMR_EVENT_LOST: lost++; printf("%7.3f s  LOST %s: %s\n", since(), e->path, e->text); break;
    case CMR_EVENT_DROPPED: dropped += e->count; printf("%7.3f s  dropped %llu frames: %s\n", since(), (unsigned long long)e->count, e->text); break;
    case CMR_EVENT_PROBLEM: printf("%7.3f s  problem: %s\n", since(), e->text); break;
    case CMR_EVENT_FAILED: failed = 1; printf("%7.3f s  FAILED: %s\n", since(), e->text); break;
    case CMR_EVENT_STOPPED: stopped = 1; printf("%7.3f s  stopped%s%s\n", since(), *e->text ? ": " : "", e->text); break;
  }
}

static void on_keyframe_needed(void* ctx) {
  (void)ctx;
  printf("%7.3f s  keyframe requested (a file cannot make one: the clip begins at its next keyframe)\n", since());
}

static int usage(void) {
  fprintf(stderr,
          "usage: pushav <in.h264> <url> [--interface cmaf|dash|hls] [--segment-ms N] [--chunk-ms N] [--fps F]\n"
          "              [--seconds S] [--speed X] [--ca root.pem] [--cert chain.pem] [--key key.pem | --psa-key ID\n"
          "              --psa-dir DIR] [--matter] [--reference-server] [--triggered --clip START:LENGTH ...\n"
          "              [--clip-folders]] [--upload-rate BPS] [--abort-at S ...]\n");
  return 2;
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 3) return usage();
  const char* input = argv[1];
  cmr_config c;
  memset(&c, 0, sizeof c);
  c.url = argv[2];
  c.core = -1;
  int interface = CMR_CMAF, matter = 0, reference = 0;
  double fps = 25, seconds = 0, speed = 1;
  const char *ca = NULL, *cert = NULL, *key = NULL, *psa_dir = NULL;
  double clip_at[16], clip_len[16];
  int clips = 0, clip_done[16] = {0};
  double abort_at[16];
  int aborts = 0, abort_done[16] = {0};
  unsigned long long upload_rate = 0;
  for (int i = 3; i < argc; i++) {
    const char* a = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : "";
    if (!strcmp(a, "--interface")) interface = !strcmp(v, "dash") ? CMR_DASH : !strcmp(v, "hls") ? CMR_HLS : CMR_CMAF, i++;
    else if (!strcmp(a, "--segment-ms")) c.segment_ms = (uint32_t)atoi(v), i++;
    else if (!strcmp(a, "--chunk-ms")) c.chunk_ms = (uint32_t)atoi(v), i++;
    else if (!strcmp(a, "--fps")) fps = atof(v), i++;
    else if (!strcmp(a, "--seconds")) seconds = atof(v), i++;
    else if (!strcmp(a, "--speed")) speed = atof(v), i++;
    else if (!strcmp(a, "--ca")) ca = v, i++;
    else if (!strcmp(a, "--cert")) cert = v, i++;
    else if (!strcmp(a, "--key")) key = v, i++;
    else if (!strcmp(a, "--psa-key")) c.psa_key_id = (uint32_t)strtoul(v, NULL, 0), i++;
    else if (!strcmp(a, "--psa-dir")) psa_dir = v, i++;
    else if (!strcmp(a, "--matter")) matter = 1;
    else if (!strcmp(a, "--reference-server")) reference = 1;
    else if (!strcmp(a, "--triggered")) c.triggered = 1;
    else if (!strcmp(a, "--clip-folders")) c.clip_folders = 1;
    else if (!strcmp(a, "--upload-rate")) upload_rate = strtoull(v, NULL, 10), i++;
    else if (!strcmp(a, "--abort-at") && aborts < 16) abort_at[aborts++] = atof(v), i++;
    else if (!strcmp(a, "--clip") && clips < 16 && sscanf(v, "%lf:%lf", &clip_at[clips], &clip_len[clips]) == 2) clips++, i++;
    else return usage();
  }
  if (fps <= 0 || speed <= 0) return usage();
  size_t size = 0;
  uint8_t* clip = (uint8_t*)read_file(input, &size);
  if (!clip) return fprintf(stderr, "cannot read %s\n", input), 1;
  frame_t* frames = NULL;
  const size_t count = split_frames(clip, size, &frames);
  const size_t total = seconds > 0 ? (size_t)(seconds * fps) : count;
  if (!count) return fprintf(stderr, "no frames in %s\n", input), 1;
  if (ca && !(c.ca_pem = read_file(ca, NULL))) return fprintf(stderr, "cannot read %s\n", ca), 1;
  if (cert && !(c.cert_pem = read_file(cert, NULL))) return fprintf(stderr, "cannot read %s\n", cert), 1;
  if (key && !(c.key_pem = read_file(key, NULL))) return fprintf(stderr, "cannot read %s\n", key), 1;
  /* PSA keeps persistent keys as files in the current folder: work there from now on. */
  if (psa_dir && chdir(psa_dir) != 0) return fprintf(stderr, "cannot enter %s\n", psa_dir), 1;
  c.interface = interface;
  c.on_event = on_event;
  c.on_keyframe_needed = on_keyframe_needed;
  if (matter) c.profile = cmr_matter_profile(interface, c.segment_ms ? c.segment_ms : 4000, c.chunk_ms, reference);

  char why[300];
  cmr_recorder* r = cmr_create(&c, why, sizeof why);
  if (!r) return fprintf(stderr, "cmr_create: %s\n", why), 1;
  const int video = cmr_add_video_track(r, "video", (uint32_t)(fps * 1000 + 0.5), 4000000);
  if (cmr_start(r) != 0) return fprintf(stderr, "cmr_start failed\n"), 1;
  if (upload_rate) cmr_set_upload_rate(r, upload_rate);
  t0 = (double)now_us() / 1e6;
  printf("%zu frames (%zu in the file) at %.2f fps, x%.1f, %s%s, to %s\n", total, count, fps, speed,
         interface == CMR_DASH ? "dash" : interface == CMR_HLS ? "hls" : "cmaf", matter ? " (Matter profile)" : "", c.url);
  const int64_t start = now_us();
  for (size_t i = 0; i < total && !failed; i++) {
    const frame_t* f = &frames[i % count];
    const int64_t capture = (int64_t)((double)i * 1e6 / fps);
    const int64_t due = start + (int64_t)((double)capture / speed);
    const int64_t wait = due - now_us();
    if (wait > 0) usleep((useconds_t)wait);
    for (int k = 0; k < clips; k++)
      if (!clip_done[k] && (double)capture / 1e6 >= clip_at[k]) {
        clip_done[k] = 1;
        if (clip_len[k] < 0) printf("%7.3f s  trigger: a clip with no end\n", since());
        else printf("%7.3f s  trigger: a clip of %.1f s\n", since(), clip_len[k]);
        cmr_begin_clip(r, clip_len[k] < 0 ? -1 : (int64_t)(clip_len[k] * 1000));
      }
    for (int k = 0; k < aborts; k++)
      if (!abort_done[k] && (double)capture / 1e6 >= abort_at[k]) {
        abort_done[k] = 1;
        printf("%7.3f s  abort: the recording stops now (Inactive)\n", since());
        cmr_abort_clip(r);
      }
    cmr_push_frame(r, video, clip + f->start, f->size, 1000000 + capture, f->keyframe);
  }
  const int ok = cmr_stop(r, 30000) == 0;
  printf("%7.3f s  %s: %llu lost, %llu dropped\n", since(), ok ? "done" : "NOT done", (unsigned long long)lost, (unsigned long long)dropped);
  cmr_destroy(r);
  if (matter) cmr_matter_profile_free(c.profile);
  free(frames);
  free(clip);
  free((void*)c.ca_pem);
  free((void*)c.cert_pem);
  free((void*)c.key_pem);
  return ok && !failed && lost == 0 ? 0 : 1;
}
