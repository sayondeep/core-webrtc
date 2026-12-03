# pushav.cmake — the Push AV line's targets (track C1 in webrtc.md).
#
# Included by the top-level CMakeLists.txt right after wr_base and BEFORE the
# WebRTC library `wr` is defined. Everything here may link wr_base and nothing
# else of ours. This file belongs to the Push AV line; the top-level file is
# shared with Track A and should rarely need to change again.
#
# The file lists live in pushav_sources.cmake (shared with the ESP32 build).
include(${CMAKE_CURRENT_LIST_DIR}/pushav_sources.cmake)

# The recorder library: grows step by step, like wr.
add_library(wr_pushav STATIC ${WR_PUSHAV_SOURCES})
target_link_libraries(wr_pushav PUBLIC wr_base)

# Unit tests of the Push AV line. Two homes:
#   tests_pushav   this line alone (also in a -DWR_PUSHAV_ONLY=ON build)
#   tests          the full build adds the same files, so ./build/tests runs everything
add_executable(tests_pushav
  tests/test_main.cpp
  tests/test_data_files.cpp
  ${WR_PUSHAV_TEST_SOURCES}
)
target_link_libraries(tests_pushav wr_pushav)
target_compile_definitions(tests_pushav PRIVATE WR_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/data")

# Tools, one per step.
add_executable(mp4_dump apps/mp4_dump.cpp)        # C1.1
target_link_libraries(mp4_dump wr_pushav)
add_executable(mp4_extract apps/mp4_extract.cpp)  # C1.2
target_link_libraries(mp4_extract wr_pushav)
add_executable(mp4_split apps/mp4_split.cpp)      # C1.4
target_link_libraries(mp4_split wr_pushav)
add_executable(cmaf_check apps/cmaf_check.cpp)    # C1.5
target_link_libraries(cmaf_check wr_pushav)
add_executable(hls_dump apps/hls_dump.cpp)        # C1.6
target_link_libraries(hls_dump wr_pushav)
add_executable(dash_dump apps/dash_dump.cpp)      # C1.7
target_link_libraries(dash_dump wr_pushav)
add_executable(mp4_init apps/mp4_init.cpp)        # C1.8
target_link_libraries(mp4_init wr_pushav)
add_executable(mp4_mux apps/mp4_mux.cpp)          # C1.9
target_link_libraries(mp4_mux wr_pushav)
add_executable(mp4_segment apps/mp4_segment.cpp)  # C1.10
target_link_libraries(mp4_segment wr_pushav)
