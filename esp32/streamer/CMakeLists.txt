# apps/streamer.cpp — the STREAMING part alone — running ON the ESP32-P4 (Step 17b).
#
# The split flavour across two machines: the signaling part stays on the Mac
# (web page, WebSocket), the P4 does the WebRTC work, and the two talk over a
# TCP link on the Wi-Fi. Later the same streamer talks to a C6 over SDIO.
#
#   Mac:   ./build/signaling --link-bind 0.0.0.0
#   P4:    . ~/esp/esp-idf-v6.2/export.sh
#          cd esp32/streamer
#          idf.py -DWR_LINK_HOST=<the Mac's IP> build
#          idf.py -p <P4 port> -b 2000000 flash monitor
#   then:  http://localhost:8080/call.html?role=viewer   (Chrome on the Mac)

cmake_minimum_required(VERSION 3.16)
include(${CMAKE_CURRENT_LIST_DIR}/../common.cmake)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(streamer)
