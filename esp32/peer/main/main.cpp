// main.cpp — the ESP32 side of apps/peer.cpp.
//
// ESP-specific here: Wi-Fi, and serving the test page from flash instead of
// from a web/ folder. The peer itself — HTTP, WebSocket, JSON, SDP parse,
// answer/offer — is the same code the Mac runs.

#include <cstdio>
#include <cstring>
#include <string>

#include "crypto/crc32.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "http/http.h"
#include "wr_board.h"
#include "wr_camera.h"

// Step 38: several viewers need sockets (esp32/lwip.defaults). A board
// sdkconfig made before that file existed keeps the old 10: say so here
// rather than fail at run time when the third viewer's page loads.
#if CONFIG_LWIP_MAX_SOCKETS < 16
#error "CONFIG_LWIP_MAX_SOCKETS < 16: set CONFIG_LWIP_MAX_SOCKETS=16 in this board's sdkconfig (see esp32/lwip.defaults)"
#endif

int peer_main(int argc, char** argv);  // apps/peer.cpp

extern const char call_html_start[] asm("_binary_call_html_start");
extern const char call_html_end[] asm("_binary_call_html_end");

// Called by apps/peer.cpp on ESP_PLATFORM instead of http::file_response().
wr::http::Response embedded_file(const std::string& path) {
  if (path == "/" || path == "/call.html") {
    wr::http::Response r;
    r.headers.emplace_back("Content-Type", wr::http::mime_type("call.html"));
    r.body.assign(call_html_start, call_html_end);
    return r;
  }
  return wr::http::text_response(404, "Not Found", "only /call.html lives on this board\n");
}

// Step 36 — the clip in the "clip" flash partition (make_clip.py), for
// apps/peer.cpp's --video flash. Memory-mapped: flash appears as ordinary
// read-only memory, nothing is copied to find it.
// Mapping switches the flash cache off for a moment, like a flash write: it
// must run on a stack in internal RAM (app_main does it once, before the
// peer's task exists; the first PSRAM-stack version asserted right here).
static const uint8_t* clip_data = nullptr;
static size_t clip_len = 0;

static bool map_flash_clip(const uint8_t** data, size_t* len) {
  const esp_partition_t* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, static_cast<esp_partition_subtype_t>(0x40), "clip");
  if (!part) return false;
  const void* map = nullptr;
  esp_partition_mmap_handle_t handle;
  if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &map, &handle) != ESP_OK) return false;
  const uint8_t* p = static_cast<const uint8_t*>(map);
  if (std::memcmp(p, "WRCLIP01", 8) != 0) return false;  // empty (ff ff ...) or something else
  uint32_t n = uint32_t(p[8]) | uint32_t(p[9]) << 8 | uint32_t(p[10]) << 16 | uint32_t(p[11]) << 24;
  uint32_t crc = uint32_t(p[12]) | uint32_t(p[13]) << 8 | uint32_t(p[14]) << 16 | uint32_t(p[15]) << 24;
  if (n == 0 || n > part->size - 16) return false;
  if (wr::crc32(p + 16, n) != crc) {
    std::printf("clip partition: CRC mismatch (half-written?): not played\n");
    return false;
  }
  *data = p + 16;
  *len = n;
  return true;  // the mapping stays for the life of the program
}

bool flash_clip(const uint8_t** data, size_t* len) {
  if (!clip_data) return false;
  *data = clip_data, *len = clip_len;
  return true;
}

// Step 37 — the camera for apps/peer.cpp's --video camera.
static wr_camera::P4Camera* g_camera = nullptr;  // for the status line (owned by peer_main)

std::unique_ptr<wr::media::Camera> open_board_camera(const std::string& mode, uint32_t bitrate, int qp_min, int qp_max,
                                                     std::string* plid, std::string* what, std::string* error) {
  wr_camera::Config c;
  if (qp_min > 0) c.qp_min = qp_min;
  if (qp_max > 0) c.qp_max = qp_max;
  if (mode == "720p30") c.width = 1280, c.height = 720, c.fps = 30;
  else if (mode != "1080p25") return (*error = "camera mode " + mode + ": use 1080p25 or 720p30"), nullptr;
  c.bitrate = bitrate;
  std::unique_ptr<wr_camera::P4Camera> cam = wr_camera::P4Camera::open(c, error);
  if (!cam) return nullptr;
  *plid = cam->profile_level_id();
  char line[160];
  std::snprintf(line, sizeof line, "camera %dx%d at %d fps (sensor mode %s), QP %d..%d, an IDR every %d frames", c.width,
                c.height, c.fps, cam->sensor_mode().c_str(), cam->config().qp_min, cam->config().qp_max, cam->config().gop);
  *what = line;
  g_camera = cam.get();
  return cam;
}

std::string board_camera_status() {
  if (!g_camera) return "";
  wr_camera::ColorStats col = g_camera->color();
  char s[192];
  // A neutral (white, grey) scene has U = V = 128; below in both = green.
  wr_camera::P4Camera::QpWindow q = g_camera->take_qp();
  std::snprintf(s, sizeof s, " | encode %.1f ms | QP %d..%d (avg %.1f, last IDR %d) | picture Y %.0f U %.1f V %.1f",
                g_camera->last_encode_us() / 1000.0, q.min, q.max, q.avg, q.idr_qp, col.y, col.u, col.v);
  return s;
}

// Step 36 — how busy each core is, once a second, from FreeRTOS's run-time
// counters (the share of time NOT spent in the two IDLE tasks). Printed only
// while it is worth reading: above 10 % on either core.
// Step 38b — and WHO is busy: every task above 2 % of a core, with the core
// it is pinned to ("*" = not pinned, runs on either). The loop, lwIP, esp-hosted
// and the camera share the chip; the total alone cannot say which one to move.
static void cpu_report_task(void*) {
  uint32_t last_idle[2] = {0, 0}, last_total = 0;
  struct Seen {
    UBaseType_t number;
    uint32_t runtime;
  };
  static Seen seen[40];
  static size_t seen_n = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    TaskStatus_t tasks[40];
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(tasks, 40, &total);
    uint32_t idle[2] = {last_idle[0], last_idle[1]};
    for (UBaseType_t i = 0; i < n; i++) {
      if (std::strcmp(tasks[i].pcTaskName, "IDLE0") == 0) idle[0] = uint32_t(tasks[i].ulRunTimeCounter);
      if (std::strcmp(tasks[i].pcTaskName, "IDLE1") == 0) idle[1] = uint32_t(tasks[i].ulRunTimeCounter);
    }
    double dt = double(uint32_t(total) - last_total);
    if (dt > 0 && last_total != 0) {
      double b0 = 100.0 * (1 - (idle[0] - last_idle[0]) / dt), b1 = 100.0 * (1 - (idle[1] - last_idle[1]) / dt);
      // Internal RAM matters apart from the total: DMA buffers (AES, Wi-Fi link)
      // can only come from there, and the 32 MB of PSRAM do not help them.
      if (b0 > 10 || b1 > 10) {
        std::printf("       cpu: core 0 %.0f %% busy, core 1 %.0f %% busy | internal RAM free %u kB (lowest ever %u kB)\n", b0, b1,
                    unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                    unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024));
        std::string line = "       tasks:";
        for (UBaseType_t i = 0; i < n; i++) {
          if (std::strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) continue;
          uint32_t before = uint32_t(tasks[i].ulRunTimeCounter);
          for (size_t k = 0; k < seen_n; k++)
            if (seen[k].number == tasks[i].xTaskNumber) before = seen[k].runtime;
          double pct = 100.0 * double(uint32_t(tasks[i].ulRunTimeCounter) - before) / dt;
          if (pct < 2) continue;
          char item[48];
          const BaseType_t core = xTaskGetCoreID(tasks[i].xHandle);  // the pinned core, or "any"
          std::snprintf(item, sizeof item, " %s %.0f%% (%s)", tasks[i].pcTaskName, pct,
                        core == tskNO_AFFINITY ? "*" : (core == 0 ? "0" : "1"));
          line += item;
        }
        std::printf("%s\n", line.c_str());
      }
    }
    seen_n = 0;
    for (UBaseType_t i = 0; i < n && seen_n < 40; i++) seen[seen_n++] = {tasks[i].xTaskNumber, uint32_t(tasks[i].ulRunTimeCounter)};
    last_idle[0] = idle[0], last_idle[1] = idle[1], last_total = uint32_t(total);
  }
}

// The peer itself: apps/peer.cpp's main, with the arguments this build was given.
static void peer_task(void*) {
  ESP_LOGI("peer", "free heap %u bytes (internal %u)", unsigned(heap_caps_get_free_size(MALLOC_CAP_DEFAULT)),
           unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));

  char prog[] = "peer";
  char port[] = "80";
  char root[] = "web";  // unused on the board: the page comes from flash
  char* argv[24] = {prog, port, root};
  int argc = 3;
#ifdef WR_PEER_CALL
  // The board places the call: it sends the offer, so Chrome starts DTLS (Step 18).
  char call[] = "--call";
  argv[argc++] = call;
#endif
#ifdef WR_PEER_PACE
  // Step 31: the pacing rate in Mbit/s (idf.py -DWR_PEER_PACE=2.5 build), or OFF.
  char pace_flag[] = "--pace", no_pace[] = "--no-pace", pace_value[] = WR_PEER_PACE;
  if (std::string(pace_value) == "OFF") argv[argc++] = no_pace;
  else argv[argc++] = pace_flag, argv[argc++] = pace_value;
#endif
#ifdef WR_PEER_ARGS
  // Step 33: further arguments, split at spaces (idf.py -DWR_PEER_ARGS="--gop 300 --drop 100" build).
  static char extra[] = WR_PEER_ARGS;
  for (char* t = std::strtok(extra, " "); t && argc < 23; t = std::strtok(nullptr, " ")) argv[argc++] = t;
#endif
  peer_main(argc, argv);
  vTaskDelete(nullptr);
}

// Step 38b — console output must not hold up the event loop. Without a
// driver, a printf on the USB-Serial-JTAG console hands the host 64 bytes and
// waits for it to collect them (~1 ms each): the 2.4 kB of an SDP printout
// stopped every viewer's video for ~40 ms. With the driver, printf copies into
// this ring buffer and returns; the USB interrupt drains it. When nobody reads
// the port, a full buffer is waited on once (50 ms), then output is dropped
// until there is room again: the board never stalls for a missing monitor.
static void console_via_driver() {
  usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
  cfg.tx_buffer_size = 16 * 1024;  // a join's burst of logs (SDPs, candidates, DTLS) fits
  if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) usb_serial_jtag_vfs_use_driver();
}

extern "C" void app_main() {
  console_via_driver();
  // Wi-Fi first, HERE: bringing it up stores settings in flash (NVS), and a
  // task that writes flash needs its stack in internal RAM.
  std::string ip = wr_board::wifi_connect();
  if (ip.empty()) return;
  std::printf("\nOpen in Chrome:  http://%s/call.html?role=viewer\n\n", ip.c_str());

  map_flash_clip(&clip_data, &clip_len);  // on this (internal) stack: see there

  // Everything after that runs on stacks in PSRAM (esp32/psram.defaults): the
  // peer's event loop (16 kB) and the report task. They never write or map flash.
  // app_main then returns, and the main task's 16 kB of internal RAM are freed.
  xTaskCreatePinnedToCoreWithCaps(cpu_report_task, "cpu_report", 4096, nullptr, 1, nullptr, 1, MALLOC_CAP_SPIRAM);
  xTaskCreatePinnedToCoreWithCaps(peer_task, "peer", 16384, nullptr, 1, nullptr, 0, MALLOC_CAP_SPIRAM);
}
