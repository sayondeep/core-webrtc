// push_av_camera.h — Step C1.25a: Matter's Push AV Stream Transport cluster on a
// camera, recorded and uploaded by the CMAF recorder (CoreRTC, track C1).
//
//   Matter controller ── AllocatePushTransport, SetTransportStatus, ManuallyTriggerTransport ──►
//     PushAvStreamTransportServer            (the SDK's cluster)
//       └► PushAvStreamTransportManager      upstream/  connectedhomeip's camera-app, near-verbatim:
//            └► PushAVTransport              upstream/  triggers, clip lengths, sessions, events
//                 ├► PushAVClipRecorder      adapters/  upstream's interface, OUR inside:
//                 └► PushAVUploader          adapters/  calls on a wr::recorder::RecorderControl
//                                                         └► Recorder + Matter profile ─► HTTP/2 + TLS
//
// What upstream did with FFmpeg (files in /tmp) and libcurl is the recorder's
// work here; everything Matter decides (when to record, how long, which
// session number, which events) stays upstream's code. The app calls add()
// and hands over the encoder's frames.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include <esp_matter.h>
#include <lib/core/DataModelTypes.h>

class CameraDeviceInterface;

namespace matter_push_av_camera {

// The camera's ONE encoder, as it really runs. (Until Camera AV Stream Management configures the
// encoder — Step 41 — an allocated stream's numbers are a wish; the manifests must state the facts.)
struct Encoder {
  uint32_t fps_milli = 25000;            // frames per 1000 s
  uint32_t bitrate = 4000000;            // bits per second, the most it makes
  uint32_t keyframe_interval_ms = 2000;  // must divide a transport's SegmentDuration
};

struct Options {
  Encoder encoder;
  // On the recorders' thread: a clip begins, the encoder should make a keyframe now.
  std::function<void()> request_keyframe;
  // On Matter's thread: the first transport was allocated (true: frames are wanted, start the
  // camera) or the last one is gone (false).
  std::function<void(bool wanted)> frames_wanted;
  // Every adaptation to connectedhomeip's push_av_server (a certification tool): see
  // matter_push_av::TransportConfig::reference_server. Never for a production server.
  bool reference_server = false;
  // Segments and MPD as upstream's Linux camera uploads them, for receivers built against it
  // (SmartThings): see matter_push_av::TransportConfig::upstream_style.
  bool upstream_style = true;
  // With upstream_style: the last MPD with one nominal duration (true) or the spec's timeline.
  bool upstream_nominal = true;
  // Ask the encoder for a keyframe at every segment boundary of a clip (RecorderConfig::
  // keyframe_every_ms), `keyframe_lead_ms` ahead: segments start on their grid, so a nominal MPD
  // is exact. The encoder is shared with live view: its viewers get these keyframes too.
  bool keyframes_at_segments = true;
  int64_t keyframe_lead_ms = 100;  // the P4's encoder answers in 64-103 ms
  // Bytes of unsent and unanswered segments kept while the uplink is slow (PSRAM, used only while
  // a backlog exists). Past it the oldest segment is let go and replaced by a grey filler. 8 MB
  // holds a whole 10 s clip at 4 Mbit/s with nothing sent (C1.25c: with live view on 2.4 GHz,
  // the library's 3 MB cut a segment of a SmartThings clip).
  size_t resend_budget = 8u << 20;
  int core = 0;  // the recorders' thread (uploads): with Wi-Fi, away from the camera
};

// Before esp_matter::start(): the Push AV Stream Transport cluster on the camera's endpoint with
// its delegate (upstream's manager), and the TLS Certificate Management and TLS Client Management
// clusters on the root endpoint. An upload's TLS — the server's root certificate, the device's
// certificate and key — comes only from what a controller provisioned there: there is no built-in
// certificate and no switch around it. Once per program.
bool add(esp_matter::endpoint_t* endpoint, CameraDeviceInterface* camera, Options options);

// After the first IP address: set the clock by SNTP (pool.ntp.org, time.google.com), in the
// background. Push AV needs the time of day: certificates are checked against it (the TLS
// clusters refuse a certificate "not valid now" — Matter's platform layer only READS the
// system clock, nothing on the chip sets it), uploads carry it (prft, manifests), and the
// spec answers AllocatePushTransport with InvalidTime without it. Once; later calls do nothing.
void start_clock();

// From the encoder's thread (one thread): every encoded frame — Annex B, its capture time, the
// source's frame counter (-1: none). Costs nothing while no transport records.
void video_frame(const uint8_t* annex_b, size_t size, int64_t capture_us, bool keyframe, int64_t index);

}  // namespace matter_push_av_camera
