// main.cpp — Step 9: the ESP32 side of stun_probe.
//
// Only TWO things here are ESP-specific:
//   1. bring up Wi-Fi and wait for an IP address (components/wr_board)
//   2. call stun_probe_main() — the exact same function the Mac runs
//
// Everything that matters (STUN encode/decode, XOR-MAPPED-ADDRESS, FINGERPRINT,
// the event loop, UDP sockets) is shared code from src/ and apps/.

#include <cstdio>

#include "esp_log.h"
#include "sdkconfig.h"
#include "wr_board.h"

int stun_probe_main(int argc, char** argv);  // apps/stun_probe.cpp

extern "C" void app_main() {
  if (wr_board::wifi_connect().empty()) return;

  // Same argv the Mac would get: stun_probe <host> <port>
  char host[64];
  char port[8];
  std::snprintf(host, sizeof host, "%s", CONFIG_WR_STUN_HOST);
  std::snprintf(port, sizeof port, "%d", CONFIG_WR_STUN_PORT);
  char prog[] = "stun_probe";
  char* argv[] = {prog, host, port, nullptr};

  int rc = stun_probe_main(3, argv);
  ESP_LOGI("step9", "stun_probe finished with %d", rc);
}
