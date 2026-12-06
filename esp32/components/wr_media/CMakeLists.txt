# wr_media as an ESP-IDF component (Step 30a) — the SAME sources the desktop
# CMakeLists.txt puts into its wr_media library: encoded frames, the frame bus,
# media sources. Needs only wr_base, so both lines of work can use it:
#
#   wr             (WebRTC stack, Track A)   REQUIRES wr_media, wr_base
#   cmaf_recorder  (CMAF recorder, C1)       may REQUIRE wr_media, never wr

set(WR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    ${WR_ROOT}/src/media/frame.cpp
    ${WR_ROOT}/src/media/frame_bus.cpp
    ${WR_ROOT}/src/media/file_source.cpp
    ${WR_ROOT}/src/media/encoder_source.cpp
    ${WR_ROOT}/src/media/camera_source.cpp
  INCLUDE_DIRS
    ${WR_ROOT}/src
  REQUIRES
    wr_base
)
