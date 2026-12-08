# recorder_demo — Step C1.24a: the P4 camera, recorded by the CMAF recorder and uploaded over Wi-Fi.
#   idf.py -B build_p4_c5 -DWR_BOARD=esp32p4_c5_core_board -DWR_RECORDER_URL=https://<Mac>:8443/up/ build
cmake_minimum_required(VERSION 3.16)
include(${CMAKE_CURRENT_LIST_DIR}/../common.cmake)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(recorder_demo)
