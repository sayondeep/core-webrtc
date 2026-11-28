idf_component_register(
  SRCS
    main.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../../../apps/stun_probe.cpp   # the desktop app, unchanged
  PRIV_REQUIRES
    wr
    nvs_flash
    esp_netif
    esp_event
    esp_wifi
)
