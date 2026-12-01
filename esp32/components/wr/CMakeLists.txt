# The WebRTC stack as an ESP-IDF component — the SAME sources the desktop
# CMakeLists.txt builds. Nothing is copied or forked: if it builds here and on
# macOS, the platform layer did its job.

set(WR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    ${WR_ROOT}/src/platform/platform.cpp
    ${WR_ROOT}/src/core/socket.cpp
    ${WR_ROOT}/src/core/loop.cpp
    ${WR_ROOT}/src/stun/message.cpp
    ${WR_ROOT}/src/crypto/crc32.cpp
    ${WR_ROOT}/src/crypto/sha1.cpp
    ${WR_ROOT}/src/crypto/hmac.cpp
    ${WR_ROOT}/src/core/tcp.cpp
    ${WR_ROOT}/src/http/http.cpp
    ${WR_ROOT}/src/core/base64.cpp
    ${WR_ROOT}/src/ws/websocket.cpp
    ${WR_ROOT}/src/ws/server.cpp
    ${WR_ROOT}/src/sdp/sdp.cpp
    ${WR_ROOT}/src/core/json.cpp
    ${WR_ROOT}/src/sdp/negotiate.cpp
    ${WR_ROOT}/src/ice/credentials.cpp
    ${WR_ROOT}/src/ice/candidate.cpp
    ${WR_ROOT}/src/ice/gatherer.cpp
    ${WR_ROOT}/src/ice/agent.cpp
    ${WR_ROOT}/src/pc/peer_connection.cpp
    ${WR_ROOT}/src/pc/local_streamer.cpp
    ${WR_ROOT}/src/harness/ws_signaling.cpp
    ${WR_ROOT}/src/pc/wire.cpp
    ${WR_ROOT}/src/pc/bridge.cpp
    ${WR_ROOT}/src/link/link.cpp
    ${WR_ROOT}/src/link/tcp_link.cpp
  INCLUDE_DIRS
    ${WR_ROOT}/src
  PRIV_REQUIRES
    esp_timer   # platform::now_ms()
    esp_hw_support  # platform::fill_random() -> esp_fill_random()
    lwip        # BSD sockets
    esp_netif   # platform::local_ipv4_addresses()
)
