set(ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    main.cpp
    ${ROOT}/apps/peer.cpp   # the desktop app, unchanged
  PRIV_REQUIRES
    wr
    wr_board
    esp_system
    esp_partition
    esp_driver_usb_serial_jtag  # Step 38b: the console through a buffer
    wr_camera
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

# Step 31: the video pacing rate in Mbit/s, or OFF (default: 10, as on the desktop).
#   idf.py -DWR_PEER_PACE=2.5 build        idf.py -DWR_PEER_PACE=OFF build
# (Tested as a string: in CMake `if(OFF)` is false, which silently dropped the OFF case.)
# Step 33: any further peer arguments, e.g. a long GOP and loss on purpose:
#   idf.py -DWR_PEER_ARGS="--gop 300 --drop 100" build      (back: -DWR_PEER_ARGS=)
if(DEFINED WR_PEER_ARGS AND NOT WR_PEER_ARGS STREQUAL "")
  target_compile_definitions(${COMPONENT_LIB} PRIVATE WR_PEER_ARGS="${WR_PEER_ARGS}")
endif()
if(DEFINED WR_PEER_PACE AND NOT WR_PEER_PACE STREQUAL "")
  target_compile_definitions(${COMPONENT_LIB} PRIVATE WR_PEER_PACE="${WR_PEER_PACE}")
endif()
