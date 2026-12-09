cmake_minimum_required(VERSION 3.5)

# CoreRTC: no KVS SDK. Instead of KVS_SDK_PATH, the example needs the
# esp-rainmaker checkout it came from (for components/esp_rainmaker), and the
# esp-hosted / esp-wifi-remote checkouts every CoreRTC app on this board uses
# (see main/idf_component.yml).
foreach(path_var RMAKER_PATH ESP_HOSTED_PATH ESP_WIFI_REMOTE_PATH)
    if(NOT DEFINED ENV{${path_var}})
        message(FATAL_ERROR "${path_var} not set in environment (see main/idf_component.yml)")
    endif()
endforeach()

set(PROJECT_VER "1.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(COMPONENTS main)
project(standalone_camera)

# CoreRTC: no slave_flasher. On the P4 + C5 core board the C5 is flashed over
# its own USB port (esp32/c5_slave), so target-firmware/ and the 'slave'
# partition are unused.
