cmake_minimum_required(VERSION 3.5)

# The RainMaker camera on esp-webrtc-solution (Steps E1a-E4) instead of CoreRTC:
# the same RainMaker part as ../standalone, with Espressif's esp_peer and its
# KVS signaling. Needs three folders (see main/idf_component.yml):
#   RMAKER_PATH     esp-rainmaker (for components/esp_rainmaker)
#   EWSOL_PATH      esp-webrtc-solution, at dc3ab92 (2026-11-03)
#   ESP_VIDEO_PATH  the registry package espressif/esp_video 2.6.0, unpacked
#                   into a folder named esp_video
#
# The camera comes up through esp_board_manager (Step E1b): the board is
# described in components/esp32_p4_c5_core_board, and its code is generated
# into components/gen_bmgr_codes (ignored by git). Once, and after changing
# the board files:
#   pip install esp-bmgr-assist
#   idf.py bmgr -b esp32_p4_c5_core_board
# Then, for the P4 + C5 core board:
#   idf.py -B build_p4_c5 -D SDKCONFIG=sdkconfig.esp32p4_c5_core_board \
#     -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.esp32p4;../../mbedtls.defaults;../../lwip.defaults;../../psram.defaults;components/gen_bmgr_codes/board_manager.defaults;sdkconfig.defaults.esp32p4_c5_core_board' \
#     build
foreach(var RMAKER_PATH EWSOL_PATH ESP_VIDEO_PATH)
    if(NOT DEFINED ENV{${var}})
        message(FATAL_ERROR "${var} not set in environment (see main/idf_component.yml)")
    endif()
endforeach()

set(PROJECT_VER "1.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(COMPONENTS main)
project(ewsol_camera)
