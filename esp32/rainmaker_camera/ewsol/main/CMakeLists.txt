idf_component_register(
    SRCS
        "app_main.c"
        "ewsol_camera.c"   # esp-webrtc-solution's side of the camera
        "sha256_psa_shim.c"   # legacy SHA-256 for their SigV4 code, on PSA (IDF 6.2)
    INCLUDE_DIRS "."
    REQUIRES "nvs_flash"
             "esp_wifi"
             "esp_timer"
             "esp_netif"
             "esp_event"
             "mbedtls"
             "kvs_signaling"   # esp-webrtc-solution: KVS signaling as master
             "esp_webrtc"      # its signaling interface (esp_peer_signaling.h)
    )

# The shim's functions are needed by kvs_signaling, which links after main:
# keep them, or the linker drops them before it sees the need.
foreach(sym mbedtls_sha256_init mbedtls_sha256_starts mbedtls_sha256_update mbedtls_sha256_finish)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u ${sym}")
endforeach()
