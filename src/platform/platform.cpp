#include "platform/platform.h"

#ifdef ESP_PLATFORM
// ---------------------------------------------------------------- ESP32 ----
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "esp_pthread.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"  // tskNO_AFFINITY
#include "esp_random.h"
#include "esp_timer.h"

namespace wr::platform {

void fill_random(uint8_t* out, size_t len) { esp_fill_random(out, len); }

int64_t now_ms() { return esp_timer_get_time() / 1000; }

int64_t now_us() { return esp_timer_get_time(); }

std::thread start_thread(const char* name, size_t stack_bytes, int priority, std::function<void()> fn, int core) {
  // The settings apply to the next thread THIS thread creates; put the
  // defaults back afterwards so other std::threads are not affected.
  esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
  cfg.stack_size = stack_bytes;
  cfg.prio = priority;
  cfg.thread_name = name;
  cfg.pin_to_core = core < 0 ? tskNO_AFFINITY : core;
#if CONFIG_SPIRAM
  // The stack in PSRAM: internal RAM is scarce (esp32/psram.defaults), and a
  // worker's stack is plain data. ONE RULE comes with it: a task whose stack
  // is in PSRAM must never write flash (NVS, OTA, a file system) NOR map it
  // (esp_partition_mmap) — the flash driver switches the cache off, PSRAM
  // with it, and asserts first. Threads started here compute and post
  // results to the loop; they do not store.
  cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#endif
  esp_pthread_set_cfg(&cfg);
  std::thread t(std::move(fn));
  esp_pthread_cfg_t defaults = esp_pthread_get_default_config();
  esp_pthread_set_cfg(&defaults);
  return t;
}

// Walk the esp_netif list (Wi-Fi station, Ethernet, ...). The list belongs to the
// TCP/IP task, so the walk runs there via esp_netif_tcpip_exec().
static esp_err_t collect(void* ctx) {
  auto* out = static_cast<std::vector<LocalAddress>*>(ctx);
  for (esp_netif_t* n = esp_netif_next_unsafe(nullptr); n; n = esp_netif_next_unsafe(n)) {
    if (!esp_netif_is_netif_up(n)) continue;
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(n, &info) != ESP_OK || info.ip.addr == 0) continue;  // no DHCP lease yet
    char ip[16];
    esp_ip4addr_ntoa(&info.ip, ip, sizeof ip);
    if (std::string(ip).compare(0, 4, "127.") == 0 || std::string(ip).compare(0, 8, "169.254.") == 0) continue;
    out->push_back({esp_netif_get_ifkey(n), ip});  // ifkey: "WIFI_STA_DEF"
  }
  return ESP_OK;
}

std::vector<LocalAddress> local_ipv4_addresses() {
  std::vector<LocalAddress> out;
  esp_netif_tcpip_exec(collect, &out);
  return out;
}

}  // namespace wr::platform

#else
// ---------------------------------------------------------- macOS / Linux --
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <chrono>
#include <cstdlib>  // arc4random_buf (macOS, glibc >= 2.36)

namespace wr::platform {

void fill_random(uint8_t* out, size_t len) { arc4random_buf(out, len); }

int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t now_us() {
  using namespace std::chrono;
  return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

std::thread start_thread(const char*, size_t, int, std::function<void()> fn, int) { return std::thread(std::move(fn)); }

std::vector<LocalAddress> local_ipv4_addresses() {
  std::vector<LocalAddress> out;
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return out;
  // One entry per (interface, address): en0 appears once for IPv4, again for IPv6, ...
  for (ifaddrs* i = list; i; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
    if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_RUNNING)) continue;
    if (i->ifa_flags & IFF_LOOPBACK) continue;
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, ip, sizeof ip);
    if (std::string(ip).compare(0, 8, "169.254.") == 0) continue;
    out.push_back({i->ifa_name, ip});
  }
  freeifaddrs(list);
  return out;
}

}  // namespace wr::platform

#endif
