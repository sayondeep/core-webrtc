# apps/peer.cpp — our WebRTC peer (a camera) — running ON the ESP32-P4.
#
# The P4 is the web server, the signaling end point and the peer, exactly like
# ./build/peer on the Mac. Open the address it prints, in Chrome on the same LAN:
#
#   http://<P4 IP>/call.html?role=viewer
#
#   . ~/esp/esp-idf-v6.2/export.sh
#   cd esp32/peer
#   idf.py set-target esp32p4
#   idf.py -p <P4 port> -b 2000000 flash monitor

cmake_minimum_required(VERSION 3.16)
include(${CMAKE_CURRENT_LIST_DIR}/../common.cmake)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(peer)
