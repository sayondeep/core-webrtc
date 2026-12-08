set(ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS main.cpp
  INCLUDE_DIRS ${ROOT}/tests   # tls_test_certs.inc: the committed test certificates
  PRIV_REQUIRES
    cmaf_recorder
    wr_media
    wr_camera
    wr_board
    esp_system
    esp_netif
    nvs_flash
)

# Where to record: idf.py -DWR_RECORDER_URL=https://192.168.0.136:8443/up/ build  (a test address, per desk)
# -DWR_RECORDER_MODE=clips: a 10 s clip every 30 s (keyframe on trigger) instead of one continuous recording.
if(NOT DEFINED WR_RECORDER_URL)
  set(WR_RECORDER_URL "")
endif()
if(NOT DEFINED WR_RECORDER_MODE)
  set(WR_RECORDER_MODE "continuous")
endif()
# -DWR_RECORDER_RATE=800000: the upload limited to 800 kbit/s (C1.23a: below the bitrate it degrades
# by design — lost segments replaced by filler). 0: no limit.
if(NOT DEFINED WR_RECORDER_RATE)
  set(WR_RECORDER_RATE 0)
endif()
# -DWR_RECORDER_ABORT_MS=5000: clips mode, each clip stopped after 5 s as Matter's Inactive does
# (C1.23b: cancelled uploads, a closing manifest naming what arrived).
if(NOT DEFINED WR_RECORDER_ABORT_MS)
  set(WR_RECORDER_ABORT_MS 0)
endif()
string(TIMESTAMP WR_BUILD_UTC "%s" UTC)  # the clock's last resort when SNTP does not answer: UTC, not local
target_compile_definitions(${COMPONENT_LIB} PRIVATE
  WR_RECORDER_URL="${WR_RECORDER_URL}" WR_RECORDER_MODE="${WR_RECORDER_MODE}" WR_BUILD_UTC=${WR_BUILD_UTC}
  WR_RECORDER_RATE=${WR_RECORDER_RATE} WR_RECORDER_ABORT_MS=${WR_RECORDER_ABORT_MS})
