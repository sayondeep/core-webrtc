# The Push AV recorder as an ESP-IDF component (track C1 in webrtc.md) — the
# SAME sources cmake/pushav.cmake puts into the desktop library wr_pushav.
#
# REQUIRES wr_base and nothing else of ours: no `wr`, no Matter, so any stack
# on the chip can use it.

set(WR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    # C1.1 — MP4 box reader
    ${WR_ROOT}/src/mp4/box.cpp
  INCLUDE_DIRS
    ${WR_ROOT}/src
  REQUIRES
    wr_base
)
