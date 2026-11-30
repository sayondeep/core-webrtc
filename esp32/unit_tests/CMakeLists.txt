# The desktop unit tests (tests/), run ON the ESP32-P4.
#
# Same test files, same framework. What this catches that the Mac cannot:
# a different compiler and C library (newlib), 32-bit RISC-V (size_t is 32 bits),
# lwIP headers, smaller stacks, and the ESP random/time functions.
#
#   . ~/esp/esp-idf-v6.2/export.sh
#   cd esp32/unit_tests
#   idf.py set-target esp32p4
#   idf.py -p <P4 port> -b 2000000 flash monitor      -> "... tests, 0 failed"

cmake_minimum_required(VERSION 3.16)
include(${CMAKE_CURRENT_LIST_DIR}/../common.cmake)
# Build only what main needs: no Wi-Fi, no esp-hosted — the tests use no network.
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(unit_tests)
