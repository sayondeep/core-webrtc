// main.cpp — the ESP32 side of apps/streamer.cpp.
//
// ESP-specific here: Wi-Fi, and where the signaling program is (a build
// setting). The streaming part itself is the same code the Mac runs.

#include <cstdio>
#include <cstring>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "wr_board.h"

int streamer_main(int argc, char** argv);  // apps/streamer.cpp

extern "C" void app_main() {
  if (std::strlen(WR_LINK_HOST) == 0) {
    ESP_LOGE("streamer", "No signaling address: build with  idf.py -DWR_LINK_HOST=<IP of the Mac> build");
    return;
  }
  std::string ip = wr_board::wifi_connect();
  if (ip.empty()) return;

  ESP_LOGI("streamer", "free heap %u bytes (internal %u)", unsigned(heap_caps_get_free_size(MALLOC_CAP_DEFAULT)),
           unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));

  char prog[] = "streamer";
  char opt[] = "--link";
  char target[] = WR_LINK_HOST ":" WR_LINK_PORT;
  char* argv[] = {prog, opt, target, nullptr};
  streamer_main(3, argv);
}
