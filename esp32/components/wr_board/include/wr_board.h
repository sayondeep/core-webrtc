// wr_board.h — the ESP-specific bits every ESP32 app of this project needs.
//
// Only board bring-up lives here (NVS, Wi-Fi via the C6, wait for an IP).
// Everything WebRTC is in the shared `wr` component, built from ../../src.

#pragma once

#include <string>

namespace wr_board {

// Initialise NVS, start Wi-Fi (SSID/password from menuconfig -> "WebRTC board"),
// block until an IPv4 address is assigned. Returns that address, e.g.
// "192.168.0.142", or "" if no SSID is configured.
std::string wifi_connect();

}  // namespace wr_board
