# wr_camera — the P4's camera with its hardware encoder, as a media::Camera
# (src/media/camera_source.h). Step 37. ESP32-P4 only.
#
# Needs Espressif's hardware drivers (idf_component.yml): esp_video for the
# capture (MIPI-CSI -> ISP -> YUV420), esp_h264 for the encoder. Shared by
# the WebRTC peer and, later, the Push AV recorder (C1.24): one camera, one
# encode, every sink on the frame bus.
idf_component_register(
  SRCS wr_camera.cpp
  INCLUDE_DIRS include
  REQUIRES wr_media
  PRIV_REQUIRES esp_timer esp_psram
)
