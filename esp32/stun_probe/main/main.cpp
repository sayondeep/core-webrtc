// main.cpp — Step 9: the ESP32 side of stun_probe.
//
// Only TWO things here are ESP-specific:
//   1. bring up Wi-Fi and wait for an IP address
//   2. call stun_probe_main() — the exact same function the Mac runs
//
// Everything that matters (STUN encode/decode, XOR-MAPPED-ADDRESS, FINGERPRINT,
// the event loop, UDP sockets) is shared code from src/ and apps/.
//
// On ESP32-P4 the esp_wifi_* calls below don't touch a radio: esp_wifi_remote
// forwards them over SDIO (esp_hosted) to the ESP32-C6 co-processor.

#include <cstdio>
#include <cstring>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

int stun_probe_main(int argc, char** argv);  // apps/stun_probe.cpp

static const char* TAG = "step9";
static EventGroupHandle_t s_events;
static constexpr EventBits_t kGotIp = BIT0;

static void on_event(void*, esp_event_base_t base, int32_t id, void* data) {
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    ESP_LOGW(TAG, "disconnected, retrying");
    esp_wifi_connect();
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    auto* e = static_cast<ip_event_got_ip_t*>(data);
    // This is the ESP32's PRIVATE (host candidate) address on the LAN.
    ESP_LOGI(TAG, "got IP " IPSTR " — this is my host candidate", IP2STR(&e->ip_info.ip));
    xEventGroupSetBits(s_events, kGotIp);
  }
}

static void wifi_connect() {
  s_events = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, nullptr));

  wifi_config_t wc = {};
  std::strncpy(reinterpret_cast<char*>(wc.sta.ssid), CONFIG_WR_WIFI_SSID, sizeof wc.sta.ssid);
  std::strncpy(reinterpret_cast<char*>(wc.sta.password), CONFIG_WR_WIFI_PASSWORD, sizeof wc.sta.password);
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
  // Low latency matters for real-time media: no modem sleep between packets.
  ESP_ERROR_CHECK(esp_wifi_start());
  esp_wifi_set_ps(WIFI_PS_NONE);

  ESP_LOGI(TAG, "connecting to \"%s\" ...", CONFIG_WR_WIFI_SSID);
  xEventGroupWaitBits(s_events, kGotIp, pdFALSE, pdTRUE, portMAX_DELAY);
}

extern "C" void app_main() {
  esp_err_t err = nvs_flash_init();  // Wi-Fi stores calibration data in NVS
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);

  if (std::strlen(CONFIG_WR_WIFI_SSID) == 0) {
    ESP_LOGE(TAG, "Set the Wi-Fi SSID: idf.py menuconfig -> WebRTC Step 9");
    return;
  }
  wifi_connect();

  // Same argv the Mac would get: stun_probe <host> <port>
  char host[64];
  char port[8];
  std::snprintf(host, sizeof host, "%s", CONFIG_WR_STUN_HOST);
  std::snprintf(port, sizeof port, "%d", CONFIG_WR_STUN_PORT);
  char prog[] = "stun_probe";
  char* argv[] = {prog, host, port, nullptr};

  int rc = stun_probe_main(3, argv);
  ESP_LOGI(TAG, "stun_probe finished with %d", rc);
}
