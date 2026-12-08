// cmaf_recorder_c.cpp — Step C1.20b: the C interface over the C++ Recorder. See cmaf_recorder.h.

#include <cstdio>
#include <cstring>
#include <string>

#include "recorder/cmaf_recorder.h"
#include "recorder/recorder.h"
#include "tls/session.h"

using namespace wr;

struct cmr_recorder {
  recorder::Recorder rec;
  cmr_recorder(recorder::RecorderConfig c, std::function<void(const recorder::Event&)> ev) : rec(std::move(c), std::move(ev)) {}
};

namespace {

int event_type(recorder::EventType t) {
  switch (t) {
    case recorder::EventType::clip_started: return CMR_EVENT_CLIP_STARTED;
    case recorder::EventType::clip_ended: return CMR_EVENT_CLIP_ENDED;
    case recorder::EventType::connection: return CMR_EVENT_CONNECTION;
    case recorder::EventType::uploaded: return CMR_EVENT_UPLOADED;
    case recorder::EventType::lost: return CMR_EVENT_LOST;
    case recorder::EventType::dropped: return CMR_EVENT_DROPPED;
    case recorder::EventType::problem: return CMR_EVENT_PROBLEM;
    case recorder::EventType::failed: return CMR_EVENT_FAILED;
    case recorder::EventType::stopped: return CMR_EVENT_STOPPED;
  }
  return -1;
}

void set_error(char* error, size_t size, const std::string& why) {
  if (error && size) std::snprintf(error, size, "%s", why.c_str());
}

}  // namespace

extern "C" {

cmr_recorder* cmr_create(const cmr_config* c, char* error, size_t error_size) {
  if (!c || !c->url) return set_error(error, error_size, "no configuration or no url"), nullptr;
  recorder::RecorderConfig rc;
  rc.url = c->url;
  // TLS: PEM in, DER to the library.
  if (c->ca_pem) rc.upload.tls.trust_roots = tls::certificates_from_pem(c->ca_pem);
  if (c->cert_pem) {
    auto chain = tls::certificates_from_pem(c->cert_pem);
    if (chain.empty()) return set_error(error, error_size, "cert_pem holds no certificate"), nullptr;
    tls::Identity id;
    id.certificate = chain[0];
    id.intermediates.assign(chain.begin() + 1, chain.end());
    if (c->psa_key_id) id.key.psa_key_id = c->psa_key_id;
    else if (c->key_pem) id.key.der = tls::der_from_pem(c->key_pem, "PRIVATE KEY");
    if (id.key.der.empty() && !id.key.psa_key_id) return set_error(error, error_size, "a certificate needs key_pem or psa_key_id"), nullptr;
    rc.upload.tls.identity = std::move(id);
  }
  rc.ingest.interface = c->interface == CMR_DASH ? ingest::Interface::dash
                        : c->interface == CMR_HLS ? ingest::Interface::hls
                                                  : ingest::Interface::cmaf;
  rc.ingest.segments.segment_ms = c->segment_ms ? c->segment_ms : 2000;
  rc.ingest.segments.chunk_ms = c->chunk_ms;
  if (c->frame_queue_bytes) rc.frame_queue_bytes = c->frame_queue_bytes;
  if (c->resend_budget) rc.upload.resend_budget = c->resend_budget;
  rc.core = c->core;
  rc.continuous = c->triggered == 0;
  rc.clip_folders = c->clip_folders != 0;
  if (c->on_keyframe_needed) {
    auto fn = c->on_keyframe_needed;
    void* kctx = c->ctx;
    rc.on_keyframe_needed = [fn, kctx] { fn(kctx); };
  }
  if (c->profile) rc.producer = *static_cast<const ingest::ProducerFactory*>(c->profile);
  if (c->utc_now_ms) {
    auto fn = c->utc_now_ms;
    void* ctx = c->ctx;
    rc.utc_now_ms = [fn, ctx] { return fn(ctx); };
  }
  auto on = c->on_event;
  void* ctx = c->ctx;
  auto ev = [on, ctx](const recorder::Event& e) {
    if (!on) return;
    cmr_event out{event_type(e.type), e.path.c_str(), e.status, e.attempt, e.count, e.text.c_str()};
    on(ctx, &out);
  };
  return new cmr_recorder(std::move(rc), ev);
}

int cmr_add_video_track(cmr_recorder* r, const char* name, uint32_t fps_milli, uint32_t bitrate) {
  if (!r || !name) return -1;
  recorder::VideoTrack t;
  t.name = name;
  t.fps_milli = fps_milli;
  t.bitrate = bitrate;
  return r->rec.add_video_track(t);
}

int cmr_start(cmr_recorder* r) { return r && r->rec.start() ? 0 : -1; }

int cmr_push_frame(cmr_recorder* r, int track, const uint8_t* data, size_t size, int64_t capture_us, int keyframe) {
  if (!r || track < 0 || !data) return -1;
  return r->rec.push_frame(size_t(track), data, size, capture_us, keyframe != 0) ? 0 : -1;
}

int cmr_begin_clip(cmr_recorder* r, int64_t length_ms) { return r && r->rec.begin_clip(length_ms) ? 0 : -1; }

void cmr_extend_clip(cmr_recorder* r, int64_t length_ms) {
  if (r) r->rec.extend_clip(length_ms);
}

void cmr_end_clip(cmr_recorder* r) {
  if (r) r->rec.end_clip();
}

void cmr_abort_clip(cmr_recorder* r) {
  if (r) r->rec.abort_clip();
}

void cmr_set_upload_rate(cmr_recorder* r, uint64_t bps) {
  if (r) r->rec.set_upload_rate(bps);
}

int cmr_stop(cmr_recorder* r, uint32_t wait_ms) { return r && r->rec.stop(wait_ms) && !r->rec.failed() ? 0 : -1; }

void cmr_destroy(cmr_recorder* r) { delete r; }

}  // extern "C"
