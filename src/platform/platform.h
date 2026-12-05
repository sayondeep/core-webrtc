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
//   - threads: stack size, priority and name (Step 30a)

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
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

// Step 30a — the same clock in microseconds. Frames are stamped with it when
// they are captured: one tick of RTP's 90 kHz video clock is 11 µs, so
// milliseconds are too coarse.
int64_t now_us();

// Step 30a — start a thread (the camera / encoder task, later the audio task).
// On the desktop a plain std::thread. On ESP-IDF std::thread is a FreeRTOS
// task underneath, created with the pthread component's defaults (3 KB of
// stack, priority 5): far too little stack for an encoder. So the stack size,
// priority and name are set first (esp_pthread_set_cfg) — the task shows up
// under that name in the FreeRTOS task list. Join it as usual.
//   stack_bytes  ignored on the desktop (threads get megabytes there)
//   priority     FreeRTOS priority (higher runs first); ignored on the desktop
//   core         Step 31: the CPU to run on (the P4 has two), -1 = any; ignored on the desktop.
//                A busy thread with a HIGHER priority than the network loop on
//                the same core starves the loop completely (found in Step 31:
//                the encoder thread at priority 5 on CPU 0 stopped all sending).
std::thread start_thread(const char* name, size_t stack_bytes, int priority, std::function<void()> fn, int core = -1);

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
