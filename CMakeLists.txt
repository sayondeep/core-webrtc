cmake_minimum_required(VERSION 3.16)
project(webrtc_from_scratch CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)   # helps the IDE jump around the code

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)            # debug symbols: step through every byte in lldb
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

# Step 8 — build exactly like ESP-IDF does by default, so anything that would
# break on the ESP32 breaks HERE first.
add_compile_options(-fno-exceptions -fno-rtti)

# The stack: one static library that grows step by step.
add_library(wr STATIC
  # Step 8 — platform layer (POSIX here, ESP-IDF on device)
  src/platform/platform.cpp
  # Step 1 — UDP + event loop
  src/core/socket.cpp
  src/core/loop.cpp
  # Step 3 — STUN message parsing
  src/stun/message.cpp
  # Step 6 — FINGERPRINT
  src/crypto/crc32.cpp
  # Step 7 — MESSAGE-INTEGRITY
  src/crypto/sha1.cpp
  src/crypto/hmac.cpp
  # Step 10 — TCP + HTTP
  src/core/tcp.cpp
  src/http/http.cpp
  # Step 11 — WebSocket
  src/core/base64.cpp
  src/ws/websocket.cpp
  src/ws/server.cpp
  # Step 13 — SDP parser
  src/sdp/sdp.cpp
  # Step 14 — JSON reader, SDP answer, ICE credentials
  src/core/json.cpp
  src/sdp/negotiate.cpp
  src/ice/credentials.cpp
  # Step 15 — ICE candidates and gathering
  src/ice/candidate.cpp
  src/ice/gatherer.cpp
  # Step 16 — connectivity checks
  src/ice/agent.cpp
  # Step 17a — PeerConnection API, the two parts, the WebSocket signaling part
  src/pc/peer_connection.cpp
  src/pc/local_streamer.cpp
  src/harness/ws_signaling.cpp
  # Step 17b — split: wire encoding, links, bridges
  src/pc/wire.cpp
  src/pc/bridge.cpp
  src/link/link.cpp
  src/link/tcp_link.cpp
)
target_include_directories(wr PUBLIC src)

# Unit tests (tiny home-made framework in tests/test.h). Run: ./build/tests
add_executable(tests
  tests/test_main.cpp
  tests/test_data_files.cpp
  tests/test_stun.cpp
  tests/test_crypto.cpp
  tests/test_http.cpp
  tests/test_ws.cpp
  tests/test_sdp.cpp
  tests/test_json.cpp
  tests/test_negotiate.cpp
  tests/test_ice.cpp
  tests/test_ice_agent.cpp
  tests/test_pc.cpp
  tests/test_split.cpp
)
target_link_libraries(tests wr)
# Tests read real captures (e.g. a Chrome offer) from tests/data.
target_compile_definitions(tests PRIVATE WR_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/data")

# Runnable programs, one per step.
add_executable(udp_echo apps/udp_echo.cpp)     # Step 1
target_link_libraries(udp_echo wr)

add_executable(stun_probe apps/stun_probe.cpp) # Step 2, 3
target_link_libraries(stun_probe wr)

add_executable(stun_server apps/stun_server.cpp) # Step 4
target_link_libraries(stun_server wr)

add_executable(http_server apps/http_server.cpp) # Step 10
target_link_libraries(http_server wr)

add_executable(ws_echo_server apps/ws_echo_server.cpp) # Step 11
target_link_libraries(ws_echo_server wr)

add_executable(signaling_server apps/signaling_server.cpp) # Step 12
target_link_libraries(signaling_server wr)

add_executable(sdp_dump apps/sdp_dump.cpp) # Step 13
target_link_libraries(sdp_dump wr)

add_executable(peer apps/peer.cpp) # Step 14 onwards: our C++ WebRTC peer (signaling + streamer together)
target_link_libraries(peer wr)

# Step 17b — the same two parts as two programs, joined by a TCP link
add_executable(signaling apps/signaling.cpp)
target_link_libraries(signaling wr)
add_executable(streamer apps/streamer.cpp)
target_link_libraries(streamer wr)
