set(ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    main.cpp
    ${ROOT}/apps/peer.cpp   # the desktop app, unchanged
  PRIV_REQUIRES
    wr
    wr_board
    esp_system
  # The test page, served from flash (the board has no web/ folder).
  EMBED_FILES
    ${ROOT}/web/call.html
)
