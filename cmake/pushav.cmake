# pushav.cmake — the Push AV line's targets (track C1 in webrtc.md).
#
# Included by the top-level CMakeLists.txt right after wr_base and BEFORE the
# WebRTC library `wr` is defined. Everything here may link wr_base and nothing
# else of ours. This file belongs to the Push AV line; the top-level file is
# shared with Track A and should rarely need to change again.

# The recorder library: grows step by step, like wr.
add_library(wr_pushav STATIC
  # C1.1 — MP4 box reader
  src/mp4/box.cpp
)
target_link_libraries(wr_pushav PUBLIC wr_base)

# Unit tests of the Push AV line. Two homes:
#   tests_pushav   this line alone (also in a -DWR_PUSHAV_ONLY=ON build)
#   tests          the full build adds the same files, so ./build/tests runs everything
set(WR_PUSHAV_TEST_SOURCES
  tests/test_mp4.cpp
)
add_executable(tests_pushav
  tests/test_main.cpp
  tests/test_data_files.cpp
  ${WR_PUSHAV_TEST_SOURCES}
)
target_link_libraries(tests_pushav wr_pushav)
target_compile_definitions(tests_pushav PRIVATE WR_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/data")

# Tools, one per step.
add_executable(mp4_dump apps/mp4_dump.cpp)   # C1.1
target_link_libraries(mp4_dump wr_pushav)
