cmake_minimum_required(VERSION 3.5)

# CoreRTC: no KVS SDK. Instead of KVS_SDK_PATH, the example needs the
# esp-rainmaker checkout it came from (for components/esp_rainmaker; see
# main/idf_component.yml).
if(NOT DEFINED ENV{RMAKER_PATH})
    message(FATAL_ERROR "RMAKER_PATH not set in environment (see main/idf_component.yml)")
endif()

set(PROJECT_VER "1.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(COMPONENTS main)
project(standalone_camera)

# CoreRTC: no slave_flasher. On the P4 + C5 core board the C5 is flashed over
# its own USB port (esp32/c5_slave_v3), so target-firmware/ and the 'slave'
# partition are unused.
