set(srcs
    "src/credentials_provider.c"
    "src/rmaker_camera.c"
    "src/sleep_command.c"
)

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    REQUIRES "nvs_flash"
             "esp_wifi"
             "esp_timer"
             "esp_netif"
             "esp_event"
             "mbedtls"
             "lwip"
    # CoreRTC: sleep_command.c's esp_console.h came through the KVS SDK's
    # components before; without them it is named here.
    PRIV_REQUIRES "console"
    )
