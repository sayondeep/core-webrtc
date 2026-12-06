# Step 36 — where SRTP's time goes on the P4, variant by variant (no network).
#
#   . ~/esp/esp-idf-v6.2/export.sh
#   cd esp32/srtp_bench
#   idf.py build && idf.py -p <port> -b 2000000 flash monitor            (debug build, -Og)
#   idf.py -B build_perf -DWR_BENCH_PERF=ON build ... flash monitor      (optimised, -O2)

cmake_minimum_required(VERSION 3.16)
include(${CMAKE_CURRENT_LIST_DIR}/../common.cmake)
if(WR_BENCH_PERF)
  list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.perf")
  set(SDKCONFIG "${CMAKE_SOURCE_DIR}/sdkconfig.esp32p4_perf")
endif()
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(srtp_bench)
