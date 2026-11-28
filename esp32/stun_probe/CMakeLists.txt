# Step 9 — stun_probe on ESP32-P4 (Wi-Fi via the C6 co-processor over esp-hosted)
#
#   . ~/esp/esp-idf-v6.2/export.sh
#   cd esp32/stun_probe
#   idf.py set-target esp32p4
#   (Wi-Fi SSID/password: sdkconfig.defaults.local, or idf.py menuconfig -> "WebRTC Step 9")
#   idf.py -p <P4 port> flash monitor

cmake_minimum_required(VERSION 3.16)

# Order: board (shared) -> app -> local Wi-Fi credentials (git-ignored).
set(SDKCONFIG_DEFAULTS
  "${CMAKE_CURRENT_LIST_DIR}/../boards/esp32p4_c6_core_board.defaults"
  "sdkconfig.defaults")
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local)
  list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../components)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(stun_probe)
