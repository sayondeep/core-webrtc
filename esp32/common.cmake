# common.cmake — included by every ESP32 app's CMakeLists.txt, before project().
#
# sdkconfig defaults, in order (later files override earlier ones):
#   1. ../boards/esp32p4_c6_core_board.defaults   the board (esp-hosted SDIO pins, ...)
#   2. <app>/sdkconfig.defaults                    the app
#   3. esp32/sdkconfig.defaults.local              Wi-Fi SSID/password (git-ignored, shared by all apps)
#
# Note: these only seed a NEW sdkconfig. After changing them: idf.py fullclean
# (or delete <app>/sdkconfig) so they are applied.

set(SDKCONFIG_DEFAULTS
  "${CMAKE_CURRENT_LIST_DIR}/boards/esp32p4_c6_core_board.defaults"
  "sdkconfig.defaults")
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local)
  list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local")
endif()

# wr (the WebRTC stack from ../src) and wr_board (Wi-Fi bring-up)
set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/components)
