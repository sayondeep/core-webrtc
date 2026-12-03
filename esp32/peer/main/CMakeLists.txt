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

# Step 18: -DWR_PEER_CALL=ON makes the board place the call (it sends the offer),
# like `peer --call` on the desktop. Chrome then starts the DTLS handshake.
#   idf.py -DWR_PEER_CALL=ON build        (back to answering: -DWR_PEER_CALL=OFF)
if(WR_PEER_CALL)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE WR_PEER_CALL=1)
endif()
