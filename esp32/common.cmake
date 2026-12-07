# common.cmake — included by every ESP32 app's CMakeLists.txt, before project().
#
# sdkconfig defaults, in order (later files override earlier ones):
#   1. ../boards/<WR_BOARD>.defaults               the board (esp-hosted SDIO pins, ...)
#   2. esp32/mbedtls.defaults                      Mbed TLS: certificates, DTLS (Step 19 onwards)
#   3. esp32/psram.defaults                        what lives in PSRAM instead of internal RAM
#   4. esp32/lwip.defaults                         sockets: enough for several viewers (Step 38)
#   5. <app>/sdkconfig.defaults                    the app
#   6. esp32/sdkconfig.defaults.local              Wi-Fi SSID/password (git-ignored, shared by all apps)
#
# Note: these only seed a NEW sdkconfig. After changing them: idf.py fullclean
# (or delete <app>/sdkconfig) so they are applied.

# Which board? Default: the P4 + C6 core board. Another one:
#
#   idf.py -B build_p4x_c5 -DWR_BOARD=esp32p4x_c5_function_ev_board build
#   idf.py -B build_p4x_c5 -p <port> -b 2000000 flash
#
# A non-default board gets its own build folder (-B) and its own sdkconfig
# (sdkconfig.<board>, set below), so two boards can be built side by side
# without one overwriting the other's configuration.
if(NOT WR_BOARD)
  set(WR_BOARD "esp32p4_c6_core_board")
endif()
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/boards/${WR_BOARD}.defaults")
  message(FATAL_ERROR "No board file esp32/boards/${WR_BOARD}.defaults")
endif()
if(NOT WR_BOARD STREQUAL "esp32p4_c6_core_board")
  set(SDKCONFIG "${CMAKE_SOURCE_DIR}/sdkconfig.${WR_BOARD}")
endif()
message(STATUS "WR board: ${WR_BOARD}")

set(SDKCONFIG_DEFAULTS
  "${CMAKE_CURRENT_LIST_DIR}/boards/${WR_BOARD}.defaults"
  "${CMAKE_CURRENT_LIST_DIR}/mbedtls.defaults"
  "${CMAKE_CURRENT_LIST_DIR}/psram.defaults"
  "${CMAKE_CURRENT_LIST_DIR}/lwip.defaults"
  "sdkconfig.defaults")
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local)
  list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local")
endif()

# wr (the WebRTC stack from ../src) and wr_board (Wi-Fi bring-up)
set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/components)
