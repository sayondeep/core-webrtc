# cmaf_recorder.cmake — the CMAF recorder's targets (track C1, "Push AV", in webrtc.md).
#
# The recorder is generic: fragmented MP4 / CMAF, HLS, DASH and their upload,
# for any stack and any receiver. Matter's Push AV is one user of it (an example).
#
# Included by the top-level CMakeLists.txt right after wr_base and BEFORE the
# WebRTC library `wr` is defined. Everything here may link wr_base and nothing
# else of ours. This file belongs to the C1 line; the top-level file is
# shared with Track A and should rarely need to change again.
#
# The file lists live in cmaf_recorder_sources.cmake (shared with the ESP32 build).
include(${CMAKE_CURRENT_LIST_DIR}/cmaf_recorder_sources.cmake)

# The recorder library: grows step by step, like wr.
add_library(cmaf_recorder STATIC ${CMAF_RECORDER_SOURCES})
target_link_libraries(cmaf_recorder PUBLIC wr_base)

# Unit tests of the recorder. Two homes:
#   tests_cmaf   this line alone (also in a -DCMAF_RECORDER_ONLY=ON build)
#   tests          the full build adds the same files, so ./build/tests runs everything
add_executable(tests_cmaf
  tests/test_main.cpp
  tests/test_data_files.cpp
  ${CMAF_RECORDER_TEST_SOURCES}
)
target_link_libraries(tests_cmaf cmaf_recorder)
target_compile_definitions(tests_cmaf PRIVATE WR_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/data")

# Tools, one per step.
add_executable(mp4_dump apps/mp4_dump.cpp)        # C1.1
target_link_libraries(mp4_dump cmaf_recorder)
add_executable(mp4_extract apps/mp4_extract.cpp)  # C1.2
target_link_libraries(mp4_extract cmaf_recorder)
add_executable(mp4_split apps/mp4_split.cpp)      # C1.4
target_link_libraries(mp4_split cmaf_recorder)
add_executable(cmaf_check apps/cmaf_check.cpp)    # C1.5
target_link_libraries(cmaf_check cmaf_recorder)
add_executable(hls_dump apps/hls_dump.cpp)        # C1.6
target_link_libraries(hls_dump cmaf_recorder)
add_executable(dash_dump apps/dash_dump.cpp)      # C1.7
target_link_libraries(dash_dump cmaf_recorder)
add_executable(mp4_init apps/mp4_init.cpp)        # C1.8
target_link_libraries(mp4_init cmaf_recorder)
add_executable(mp4_mux apps/mp4_mux.cpp)          # C1.9
target_link_libraries(mp4_mux cmaf_recorder)
add_executable(mp4_segment apps/mp4_segment.cpp)  # C1.10
target_link_libraries(mp4_segment cmaf_recorder)
add_executable(cmaf_ingest apps/cmaf_ingest.cpp)  # C1.15b
target_link_libraries(cmaf_ingest cmaf_recorder)
add_executable(h2_server apps/h2_server.cpp)      # C1.16
target_link_libraries(h2_server cmaf_recorder)
add_executable(h2_client apps/h2_client.cpp)      # C1.16
target_link_libraries(h2_client cmaf_recorder)
add_executable(h2_upload apps/h2_upload.cpp)      # C1.18b
target_link_libraries(h2_upload cmaf_recorder)
add_executable(h2_receiver apps/h2_receiver.cpp)  # C1.18c
target_link_libraries(h2_receiver cmaf_recorder)
add_executable(tls_device apps/tls_device.cpp)    # C1.19b
target_link_libraries(tls_device cmaf_recorder)
add_executable(upload_check apps/upload_check.cpp)  # C1.20a
target_link_libraries(upload_check cmaf_recorder)
# C1.20b — pushav: plain C over the recorder's C interface. Links the recorder and the Matter
# adapter (Matter's rules, for --matter) — no Matter SDK, no WebRTC (apps/link_check.sh checks it).
add_executable(pushav apps/pushav.c)
target_link_libraries(pushav cmaf_matter)
set_target_properties(pushav PROPERTIES LINKER_LANGUAGE CXX C_STANDARD 11)

# Matter's Push AV as an example ON TOP of the library (C1.15e): Matter's names,
# manifest rules and sessions as settings — nothing Matter is in cmaf_recorder.
add_library(cmaf_matter STATIC ${CMAF_MATTER_SOURCES})
target_link_libraries(cmaf_matter PUBLIC cmaf_recorder)
add_executable(matter_push_av examples/matter_push_av/main.cpp)
target_link_libraries(matter_push_av cmaf_matter)

