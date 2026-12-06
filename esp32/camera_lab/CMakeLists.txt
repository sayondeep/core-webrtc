# Step 35 — the camera experiment, no WebRTC: what the P4's hardware H.264
# encoder and the SC2336 camera really produce. Runs a series of experiments
# at boot, prints the analysis (our own Step 27/29 analyzer, on the board),
# then serves the recorded streams over HTTP for the Mac:
#
#   . ~/esp/esp-idf-v6.2/export.sh
#   cd esp32/camera_lab
#   idf.py -B build_p4_c5 -DWR_BOARD=esp32p4_c5_core_board build
#   idf.py -B build_p4_c5 -DWR_BOARD=esp32p4_c5_core_board -p <port> -b 2000000 flash monitor
#   curl -O http://<P4 IP>/camera_1080p.h264     (the list: http://<P4 IP>/)

cmake_minimum_required(VERSION 3.16)
include(${CMAKE_CURRENT_LIST_DIR}/../common.cmake)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(camera_lab)
