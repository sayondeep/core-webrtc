
idf_component_register(
    SRCS
        "app_main.c"
        "corertc_camera.cpp"   # CoreRTC: our stack's side of the camera
    INCLUDE_DIRS "."
    REQUIRES "nvs_flash"
             "esp_wifi"
             "esp_timer"
             "esp_netif"
             "esp_event"
             "mbedtls"
             "lwip"
             "wr"     # CoreRTC (esp32/components): the WebRTC stack and its KVS signaling client
             "wr_media"   # frames and the frame bus
             "wr_camera"  # the P4's camera and hardware H.264 encoder (Step 37)
    )
