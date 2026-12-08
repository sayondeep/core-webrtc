# Matter's Push AV Stream Transport on a camera, recorded by the CMAF recorder
# (track C1, Step C1.25 in webrtc.md).
#
#   upstream/   connectedhomeip examples/camera-app, near-verbatim (see README.md):
#               the cluster delegate and the per-transport trigger / session logic
#   adapters/   upstream's PushAVClipRecorder and PushAVUploader — same interface,
#               our inside: calls on wr::recorder::RecorderControl
#   examples/matter_push_av (repo root): Matter's names and sessions as a profile
#               of the generic recorder
#
# REQUIRES cmaf_recorder (the generic library: it never names Matter) and
# esp_matter. No `wr`: frames come through push_av_camera.h from whatever
# encoder the app has.

set(WR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    push_av_camera.cpp
    adapters/pushav-clip-recorder.cpp
    adapters/uploader/pushav-uploader.cpp
    upstream/pushav-transport.cpp
    upstream/clusters/push-av-stream-transport/push-av-stream-manager.cpp
    upstream/tls/tls-certificate-management-instance.cpp
    upstream/tls/tls-client-management-instance.cpp
    ${WR_ROOT}/examples/matter_push_av/matter_push_av.cpp
    ${WR_ROOT}/examples/matter_push_av/matter_profile.cpp
  INCLUDE_DIRS
    include
  PRIV_INCLUDE_DIRS
    .
    adapters
    upstream
    upstream/clusters/push-av-stream-transport
    upstream/tls
    ${WR_ROOT}/examples/matter_push_av
    # camera-device-interface.h: the camera example's interface, which upstream's
    # manager is written against (stream allocations, privacy modes, bandwidth).
    ${WR_ROOT}/esp32/matter_camera/common
  REQUIRES
    cmaf_recorder
    esp_matter
    esp_netif   # SNTP: the time of day (start_clock)
)

set_property(TARGET ${COMPONENT_LIB} PROPERTY CXX_STANDARD 17)
target_compile_options(${COMPONENT_LIB} PRIVATE "-DCHIP_HAVE_CONFIG_H")
# IDF 6.2's GCC enforces [[nodiscard]] on CHIP_ERROR; upstream's files ignore a few
# returned errors (as the camera example's own delegates do). Kept as warnings.
target_compile_options(${COMPONENT_LIB} PRIVATE "-Wno-error=unused-result")
# Upstream's log lines print uint32_t with %u / %d (right on Linux, where they were written; on
# this 32-bit RISC-V uint32_t is `unsigned long`). Not ours to rewrite: no format check for the
# upstream files only — ours keep it.
set_source_files_properties(
  upstream/pushav-transport.cpp
  upstream/clusters/push-av-stream-transport/push-av-stream-manager.cpp
  upstream/tls/tls-certificate-management-instance.cpp
  upstream/tls/tls-client-management-instance.cpp
  PROPERTIES COMPILE_OPTIONS "-Wno-format")
