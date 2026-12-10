# esp-webrtc-solution's KVS signaling (components/esp_webrtc/impl/kvs_signaling
# at dc3ab92), copied here so the camera can change it (Steps E1a, E2, E4).
# Changes from the original are marked "CoreRTC fix" / "CoreRTC" in the sources.
# The SigV4 library is used from the checkout, unchanged.
set(SIGV4_DIR $ENV{EWSOL_PATH}/components/esp_webrtc/impl/kvs_signaling/sigv4)
include(${SIGV4_DIR}/sigv4FilePaths.cmake)

idf_component_register(
    SRCS "https_client.c" "kvs_signaling.c" ${SIGV4_SOURCES}
    INCLUDE_DIRS "." ${SIGV4_INCLUDE_PUBLIC_DIRS}
    REQUIRES esp_http_client esp_websocket_client webrtc_utils mbedtls
)
