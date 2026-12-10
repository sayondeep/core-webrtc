cmake_minimum_required(VERSION 3.5)

# The RainMaker camera on esp-webrtc-solution (Step E1) instead of CoreRTC:
# the same RainMaker part as ../standalone, with Espressif's esp_peer and its
# KVS signaling. Needs two checkouts (see main/idf_component.yml):
#   RMAKER_PATH  esp-rainmaker (for components/esp_rainmaker)
#   EWSOL_PATH   esp-webrtc-solution, at dc3ab92 (2026-11-03)
foreach(var RMAKER_PATH EWSOL_PATH)
    if(NOT DEFINED ENV{${var}})
        message(FATAL_ERROR "${var} not set in environment (see main/idf_component.yml)")
    endif()
endforeach()

set(PROJECT_VER "1.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(COMPONENTS main)
project(ewsol_camera)
