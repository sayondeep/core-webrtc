// platform.h — the ONLY place that knows whether we run on macOS/Linux or ESP32.
//
// Everything else in the stack calls these functions and stays portable.
// ESP-IDF defines ESP_PLATFORM for every component it builds, so a plain
// #ifdef picks the right implementation at compile time.
//
// What does NOT need wrapping (same API on both, verified in ESP-IDF v5.5):
//   - BSD sockets: socket/bind/sendto/recvfrom/getaddrinfo/inet_ntop  (lwIP)
//   - poll()   (ESP-IDF newlib implements it on top of select())
//   - fcntl(O_NONBLOCK), printf
//
// What DOES differ, and lives here:
//   - secure random bytes (ICE ufrag/pwd, STUN transaction IDs, DTLS, SRTP)
//   - monotonic clock (timers, RTT, retransmission, pacing)
//   - the list of network interfaces (ICE host candidates, Step 15)

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wr::platform {

// Cryptographically secure random bytes.
//   macOS/Linux : arc4random_buf (kernel CSPRNG)
//   ESP32       : esp_fill_random (hardware RNG; truly random once Wi-Fi/BT is on)
void fill_random(uint8_t* out, size_t len);

// Milliseconds from a clock that never jumps backwards (unlike wall time,
// which NTP can step). Only differences between two values are meaningful.
//   macOS/Linux : std::chrono::steady_clock
//   ESP32       : esp_timer_get_time() (µs since boot)
int64_t now_ms();

// Step 15 — one usable IPv4 address of this machine: an ICE host candidate.
struct LocalAddress {
  std::string interface;  // "en0" (macOS), "wlan0" (Linux), "WIFI_STA_DEF" (ESP-IDF Wi-Fi station)
  std::string ip;         // "192.168.0.105"
};

// Interfaces that are up, without loopback (127.x: unreachable from another
// device) and link-local (169.254.x: no DHCP answer — a sign of a broken link).
//   macOS/Linux : getifaddrs()
//   ESP32       : esp_netif (lwIP has no getifaddrs)
// IPv4 only for now; IPv6 host candidates are a later refinement.
std::vector<LocalAddress> local_ipv4_addresses();

}  // namespace wr::platform
