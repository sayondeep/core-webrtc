// main.cpp — the ESP32 side of apps/peer.cpp.
//
// ESP-specific here: Wi-Fi, and serving the test page from flash instead of
// from a web/ folder. The peer itself — HTTP, WebSocket, JSON, SDP parse,
// answer/offer — is the same code the Mac runs.

#include <cstdio>
#include <cstring>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "http/http.h"
#include "wr_board.h"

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

extern "C" void app_main() {
  std::string ip = wr_board::wifi_connect();
  if (ip.empty()) return;

  ESP_LOGI("peer", "free heap %u bytes (internal %u)", unsigned(heap_caps_get_free_size(MALLOC_CAP_DEFAULT)),
           unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
  std::printf("\nOpen in Chrome:  http://%s/call.html?role=viewer\n\n", ip.c_str());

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
}
