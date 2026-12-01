set(ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    main.cpp
    ${ROOT}/apps/streamer.cpp   # the desktop app, unchanged
  PRIV_REQUIRES
    wr
    wr_board
    esp_system
)

# Where the signaling program runs: idf.py -DWR_LINK_HOST=192.168.0.10 [-DWR_LINK_PORT=9000] build
# (a build setting, not Kconfig: it is a test address, different on every desk)
if(NOT DEFINED WR_LINK_HOST)
  set(WR_LINK_HOST "")
endif()
if(NOT DEFINED WR_LINK_PORT)
  set(WR_LINK_PORT 9000)
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE
  WR_LINK_HOST="${WR_LINK_HOST}" WR_LINK_PORT="${WR_LINK_PORT}")
