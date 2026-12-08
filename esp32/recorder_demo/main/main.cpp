// main.cpp — Step C1.24a: the P4 camera, recorded. Track A's camera (wr_camera, Steps 35-37)
// puts each encoded frame on a FrameBus; a sink hands it to the CMAF recorder (C1.20-C1.22),
// which uploads over Wi-Fi (through the C5) to a DASH-IF receiver — h2_receiver on the Mac,
// whose folder apps/serve_cors.py shows to a browser player.
//
//   camera thread (core 1) → FrameBus (this loop) → RecorderSink → Recorder (its thread, core 0)
//                                    ↑ request_keyframe  ←  on_keyframe_needed (a clip begins)
//
// Build: idf.py -B build_p4_c5 -DWR_BOARD=esp32p4_c5_core_board
//          -DWR_RECORDER_URL=https://<Mac>:8443/up/ [-DWR_RECORDER_MODE=clips] build
// On the Mac: h2_receiver 8443 --bind <Mac> --tls ... with the committed test certificates
// (apps/gen_test_certs.py --pem-from-inc tests/tls_test_certs.inc build-cmaf/tls_inc).

#include <sys/time.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "media/camera_source.h"
#include "media/frame_bus.h"
#include "nvs_flash.h"
#include "recorder/recorder.h"
#include "wr_board.h"
#include "wr_camera.h"

using namespace wr;

static const char* TAG = "recorder_demo";

namespace {

#include "tls_test_certs.inc"  // the committed TEST certificates (tests/): never for a product

Bytes der(const uint8_t* p, size_t n) { return Bytes(p, p + n); }

// Every frame of the bus to the recorder: a copy, at once (Recorder::push_frame never blocks).
struct RecorderSink : media::FrameSink {
  recorder::Recorder& rec;
  uint32_t offered = 0, taken = 0;
  explicit RecorderSink(recorder::Recorder& r) : rec(r) {}
  void on_frame(const media::FramePtr& f) override {
    offered++;
    // f->index: the camera's frame counter — tells a late frame from a lost one (C1.24a).
    if (rec.push_frame(0, f->data.data(), f->data.size(), f->capture_us, f->keyframe, int64_t(f->index))) taken++;
  }
};

// UTC: certificates are checked against it (TLS), every segment carries it (prft) — and a LIVE
// player compares the MPD's availabilityStartTime with the server's clock: a board clock off by
// hours makes the stream "start in hours" and nothing plays (found on the first run: the build
// time fallback was the Mac's LOCAL time read as UTC, 5.5 h ahead). SNTP first — two names and one
// address (in case DNS is what fails); without an answer the build time as a UTC epoch (CMake),
// right for the test certificates but off by the build's age for live players: said so.
void set_clock() {
  esp_sntp_config_t c = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
      3, ESP_SNTP_SERVER_LIST("pool.ntp.org", "time.google.com", "216.239.35.0"));
  esp_netif_sntp_init(&c);
  if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(20000)) == ESP_OK) {
    ESP_LOGI(TAG, "clock set by SNTP: %lld (UTC seconds)", (long long)std::time(nullptr));
    return;
  }
  timeval tv{time_t(WR_BUILD_UTC), 0};
  settimeofday(&tv, nullptr);
  ESP_LOGW(TAG, "no SNTP answer: the clock is the build time (UTC %lld) — fine for the test certificates, but a live "
                "player will be off by the build's age", (long long)WR_BUILD_UTC);
}

// CPU load per core, and the recorder thread's own share, since the last call — from FreeRTOS's
// run-time counters (CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS): busy = 100 % - the idle task's time.
std::string cpu_load() {
  static uint32_t last_total = 0, last_idle[2] = {0, 0}, last_rec = 0;
  const UBaseType_t n = uxTaskGetNumberOfTasks();
  std::vector<TaskStatus_t> tasks(n + 4);
  configRUN_TIME_COUNTER_TYPE total = 0;
  const UBaseType_t got = uxTaskGetSystemState(tasks.data(), UBaseType_t(tasks.size()), &total);
  uint32_t idle[2] = {0, 0}, rec = 0;
  for (UBaseType_t i = 0; i < got; i++) {
    const std::string name = tasks[i].pcTaskName;
    if (name == "IDLE0") idle[0] = uint32_t(tasks[i].ulRunTimeCounter);
    else if (name == "IDLE1") idle[1] = uint32_t(tasks[i].ulRunTimeCounter);
    else if (name == "recorder") rec = uint32_t(tasks[i].ulRunTimeCounter);
  }
  const uint32_t dt = uint32_t(total) - last_total;
  char out[96] = "cpu: first sample";
  if (last_total && dt)
    std::snprintf(out, sizeof out, "cpu: core0 %u%% core1 %u%% (recorder thread %u%%)",
                  100 - unsigned(uint64_t(idle[0] - last_idle[0]) * 100 / dt), 100 - unsigned(uint64_t(idle[1] - last_idle[1]) * 100 / dt),
                  unsigned(uint64_t(rec - last_rec) * 100 / dt));
  last_total = uint32_t(total), last_idle[0] = idle[0], last_idle[1] = idle[1], last_rec = rec;
  return out;
}

void status(recorder::Recorder& rec, const RecorderSink& sink, const media::CameraSource& source) {
  const auto s = rec.stats();
  std::printf("[status] camera %u frames (%u dropped by the loop) | recorder: offered %u, taken %u, recorded %llu, clips %llu, "
              "dropped %llu queue / %llu waiting, lost %llu (replaced %llu), late %llu | upload backlog %llu KB in %llu, memory %llu KB | %s | heap: internal %u KB (min %u KB), PSRAM %u KB\n",
              unsigned(source.frames_posted()), unsigned(source.pictures_dropped()), unsigned(sink.offered), unsigned(sink.taken),
              (unsigned long long)s.frames, (unsigned long long)s.clips, (unsigned long long)s.dropped_queue,
              (unsigned long long)s.dropped_waiting, (unsigned long long)s.lost, (unsigned long long)s.replaced,
              (unsigned long long)s.late_frames, (unsigned long long)(s.backlog_bytes / 1024), (unsigned long long)s.pending_uploads,
              (unsigned long long)(s.memory_bytes / 1024), cpu_load().c_str(),
              unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
              unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
              unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

}  // namespace

extern "C" void app_main() {
  if (std::strlen(WR_RECORDER_URL) == 0) {
    ESP_LOGE(TAG, "No receiver: build with  idf.py -DWR_RECORDER_URL=https://<Mac>:8443/up/ build");
    return;
  }
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }
  if (wr_board::wifi_connect().empty()) return;
  set_clock();

  // The camera: 1080p25, 4 Mbit/s, an IDR every 2 s (one per 2 s segment) — and one on request.
  wr_camera::Config cc;
  cc.gop = 50;
  std::string error;
  std::unique_ptr<wr_camera::P4Camera> camera = wr_camera::P4Camera::open(cc, &error);
  if (!camera) {
    ESP_LOGE(TAG, "camera: %s", error.c_str());
    return;
  }
  ESP_LOGI(TAG, "camera %dx%d at %d fps, profile-level-id %s", cc.width, cc.height, cc.fps, camera->profile_level_id().c_str());

  EventLoop loop;
  media::CameraSource::Options co;
  co.core = 1;  // the capture thread away from Wi-Fi and the recorder (core 0)
  media::CameraSource source(loop, *camera, co);
  media::FrameBus bus(&source);

  const bool clips = std::strcmp(WR_RECORDER_MODE, "clips") == 0;
  recorder::RecorderConfig rc;
  rc.url = WR_RECORDER_URL;
  rc.upload.tls.trust_roots = {der(kEcRootCert, sizeof kEcRootCert)};
  rc.upload.tls.server_name = "ingest.test";  // the test server certificate's name (it also names 127.0.0.1 only)
  tls::Identity id;
  id.certificate = der(kClientCert, sizeof kClientCert);
  id.intermediates = {der(kEcIntermediateCert, sizeof kEcIntermediateCert)};
  id.key.der = der(kClientKey, sizeof kClientKey);
  rc.upload.tls.identity = id;
  rc.ingest.interface = ingest::Interface::dash;
  rc.ingest.segments.segment_ms = 2000;
  rc.continuous = !clips;
  rc.clip_folders = clips;
  rc.core = 0;
  rc.on_keyframe_needed = [&loop, &bus] { loop.post([&bus] { bus.request_keyframe(); }); };  // the bus is the loop's
  recorder::Recorder rec(rc, [](const recorder::Event& e) {
    if (e.type == recorder::EventType::uploaded && e.status / 100 == 2 && e.attempt == 1) {
      std::printf("[rec] %d %s\n", e.status, e.path.c_str());
      return;
    }
    std::printf("[rec] %s%s%s%s%s\n", recorder::event_name(e.type), e.path.empty() ? "" : " ", e.path.c_str(),
                e.text.empty() ? "" : ": ", e.text.c_str());
  });
  recorder::VideoTrack t;
  t.fps_milli = uint32_t(cc.fps) * 1000;
  t.bitrate = cc.bitrate;
  t.keyframe_interval_ms = 2000;
  rec.add_video_track(t);
  if (WR_RECORDER_RATE > 0) rec.set_upload_rate(WR_RECORDER_RATE);  // C1.23a: e.g. half the bitrate, to watch it degrade
  if (!rec.start(&error)) {
    ESP_LOGE(TAG, "recorder: %s", error.c_str());
    return;
  }

  RecorderSink sink(rec);
  bus.attach(&sink);  // starts the camera
  ESP_LOGI(TAG, "recording %s to %s", clips ? "a 10 s clip every 30 s" : "continuously", WR_RECORDER_URL);

  std::function<void()> tick = [&] {
    status(rec, sink, source);
    loop.add_timer(5000, tick);
  };
  loop.add_timer(5000, tick);
  std::function<void()> trigger = [&] {
    std::printf("[trigger] a 10 s clip\n");
    rec.begin_clip(10000);
    if (WR_RECORDER_ABORT_MS > 0)  // C1.23b: Matter's Inactive partway through
      loop.add_timer(WR_RECORDER_ABORT_MS, [&rec] {
        std::printf("[trigger] Inactive: abort the clip\n");
        rec.abort_clip();
      });
    loop.add_timer(30000, trigger);
  };
  if (clips) loop.add_timer(3000, trigger);
  loop.run();
}
