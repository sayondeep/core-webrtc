idf_component_register(
  SRCS wr_board.cpp
  INCLUDE_DIRS include
  PRIV_REQUIRES nvs_flash esp_netif esp_event esp_wifi
)
