# Step 9 — stun_probe on ESP32-P4 (Wi-Fi via the C6 co-processor over esp-hosted)
#
#   . ~/esp/esp-idf-v6.2/export.sh
#   cd esp32/stun_probe
#   idf.py set-target esp32p4
#   (Wi-Fi SSID/password: ../sdkconfig.defaults.local, or idf.py menuconfig -> "WebRTC board")
#   idf.py -p <P4 port> -b 2000000 flash monitor

cmake_minimum_required(VERSION 3.16)

include(${CMAKE_CURRENT_LIST_DIR}/../common.cmake)  # board defaults, Wi-Fi credentials, components

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(stun_probe)
