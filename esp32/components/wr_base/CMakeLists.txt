# wr_base as an ESP-IDF component — the shared base of both lines of work:
# platform layer, sockets, event loop, byte helpers, hashes. The SAME sources
# the desktop CMakeLists.txt puts into its wr_base library.
#
#   wr             (WebRTC stack, Track A)   REQUIRES wr_base
#   cmaf_recorder  (CMAF recorder, C1)       REQUIRES wr_base, and never wr

set(WR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    ${WR_ROOT}/src/platform/platform.cpp
    ${WR_ROOT}/src/core/socket.cpp
    ${WR_ROOT}/src/core/loop.cpp
    ${WR_ROOT}/src/crypto/crc32.cpp
    ${WR_ROOT}/src/crypto/sha1.cpp
    ${WR_ROOT}/src/crypto/hmac.cpp
    ${WR_ROOT}/src/core/tcp.cpp
    ${WR_ROOT}/src/core/base64.cpp
    ${WR_ROOT}/src/core/json.cpp
    ${WR_ROOT}/src/crypto/psa_init.cpp
    ${WR_ROOT}/src/crypto/sha256.cpp
    ${WR_ROOT}/src/crypto/aes.cpp
    ${WR_ROOT}/src/tls/session.cpp   # C1.19a TLS client/server; here since Step R3b (recorder + KVS signaling)
    ${WR_ROOT}/src/h264/bits.cpp
    ${WR_ROOT}/src/h264/nal.cpp
    ${WR_ROOT}/src/h264/sps.cpp
    ${WR_ROOT}/src/h264/pps.cpp
    ${WR_ROOT}/src/h264/slice.cpp
    ${WR_ROOT}/src/h264/access_unit.cpp
    ${WR_ROOT}/src/h264/pcm_encoder.cpp
    ${WR_ROOT}/src/h264/stats.cpp
  INCLUDE_DIRS
    ${WR_ROOT}/src
  # REQUIRES (public): whoever requires wr_base can use Mbed TLS too (Step 19) —
  # wr for DTLS and SRTP, the CMAF recorder for its TLS client. ESP-IDF ships
  # the library; its options are in esp32/mbedtls.defaults.
  REQUIRES
    mbedtls
  PRIV_REQUIRES
    esp_timer   # platform::now_ms()
    esp_hw_support  # platform::fill_random() -> esp_fill_random()
    lwip        # BSD sockets
    esp_netif   # platform::local_ipv4_addresses()
    pthread     # platform::start_thread() -> esp_pthread_set_cfg()
)
