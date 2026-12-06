// wr_camera.cpp — see include/wr_camera.h. Step 37.

#include "wr_camera.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "esp_h264_enc_single_hw.h"
#include "h264/nal.h"
#include "h264/slice.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "linux/videodev2.h"

namespace wr_camera {

namespace {

constexpr int kBuffers = 3;
// The P4 core boards' camera connector (Step 35: the SC2336 answered here).
constexpr gpio_num_t kSccbScl = GPIO_NUM_8, kSccbSda = GPIO_NUM_7;

bool fail(std::string* error, const std::string& why) {
  if (error) *error = why;
  return false;
}

}  // namespace

struct P4Camera::Impl {
  int fd = -1;
  uint8_t* buffers[kBuffers] = {};
  size_t buffer_len = 0;
  bool queued[kBuffers] = {};
  esp_h264_enc_handle_t enc = nullptr;
  esp_h264_enc_param_hw_handle_t param = nullptr;
  uint8_t* out = nullptr;
  size_t out_cap = 0;
  uint32_t pts = 0;
  wr::h264::ParameterSets params;  // the stream's SPS/PPS, for reading P-frames' slice headers
};

P4Camera::P4Camera(const Config& c) : cfg_(c), impl_(new Impl) {}

P4Camera::~P4Camera() {
  stop();
  Impl& m = *impl_;
  if (m.enc) esp_h264_enc_close(m.enc), esp_h264_enc_del(m.enc);
  if (m.out) heap_caps_free(m.out);
  for (int i = 0; i < kBuffers; i++)
    if (m.buffers[i]) munmap(m.buffers[i], m.buffer_len);
  if (m.fd >= 0) close(m.fd);
}

std::unique_ptr<P4Camera> P4Camera::open(const Config& config, std::string* error) {
  Config c = config;
  if (c.gop <= 0) c.gop = 2 * c.fps;
  std::unique_ptr<P4Camera> cam(new P4Camera(c));
  Impl& m = *cam->impl_;

  // esp_video: the sensor on the SCCB bus, MIPI-CSI, the ISP and its auto
  // exposure / white balance. Once per boot.
  static bool video_ready = false;
  if (!video_ready) {
    esp_video_init_csi_config_t csi = {};
    csi.sccb_config.init_sccb = true;
    csi.sccb_config.i2c_config.port = 0;
    csi.sccb_config.i2c_config.scl_pin = kSccbScl;
    csi.sccb_config.i2c_config.sda_pin = kSccbSda;
    csi.sccb_config.freq = 100000;
    csi.reset_pin = GPIO_NUM_NC;
    csi.pwdn_pin = GPIO_NUM_NC;
    esp_video_init_config_t vcfg = {};
    vcfg.csi = &csi;
    esp_err_t err = esp_video_init(&vcfg);
    if (err != ESP_OK) return fail(error, std::string("esp_video_init: ") + esp_err_to_name(err) + " (no camera?)"), nullptr;
    video_ready = true;
  }
  m.fd = ::open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
  if (m.fd < 0) return fail(error, "cannot open " + std::string(ESP_VIDEO_MIPI_CSI_DEVICE_NAME)), nullptr;

  // The sensor mode: the one with this size and frame rate (RAW10, 2 lanes
  // preferred). The sensor switches at run time; the list depends on which
  // modes sdkconfig compiled in.
  esp_cam_sensor_format_t chosen = {};
  bool found = false;
  for (uint32_t i = 0; i < 32; i++) {
    v4l2_sensor_format_enum e = {};
    e.index = i;
    if (ioctl(m.fd, VIDIOC_ENUM_SENSOR_FMT, &e) != 0) break;
    const esp_cam_sensor_format_t& f = e.format;
    if (f.width != c.width || f.height != c.height || f.fps != c.fps || !f.name) continue;
    bool better = !found || (std::strstr(f.name, "2lane") && std::strstr(f.name, "RAW10"));
    if (better) chosen = f, found = true;
  }
  if (!found) {
    char why[96];
    std::snprintf(why, sizeof why, "the sensor has no %dx%d at %d fps (sdkconfig: CONFIG_CAMERA_SC2336_MIPI_*)", c.width,
                  c.height, c.fps);
    return fail(error, why), nullptr;
  }
  if (ioctl(m.fd, VIDIOC_S_SENSOR_FMT, &chosen) != 0) return fail(error, "cannot set the sensor mode"), nullptr;
  cam->sensor_mode_ = chosen.name;

  v4l2_format fmt = {};
  fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  fmt.fmt.pix.width = uint32_t(c.width);
  fmt.fmt.pix.height = uint32_t(c.height);
  fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;  // the ISP's YUV420 = the encoder's O_UYY_E_VYY
  if (ioctl(m.fd, VIDIOC_S_FMT, &fmt) != 0) return fail(error, "cannot set YUV420 output"), nullptr;

  // A frame never takes longer than this: next_frame() returns, stop() is quick.
  timeval timeout = {0, 200 * 1000};
  ioctl(m.fd, VIDIOC_S_DQBUF_TIMEOUT, &timeout);

  v4l2_requestbuffers req = {};
  req.count = kBuffers;
  req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  req.memory = V4L2_MEMORY_MMAP;
  if (ioctl(m.fd, VIDIOC_REQBUFS, &req) != 0) return fail(error, "cannot get capture buffers"), nullptr;
  for (int i = 0; i < kBuffers; i++) {
    v4l2_buffer b = {};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = uint32_t(i);
    if (ioctl(m.fd, VIDIOC_QUERYBUF, &b) != 0) return fail(error, "cannot query a capture buffer"), nullptr;
    m.buffers[i] = static_cast<uint8_t*>(mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, m.fd, b.m.offset));
    m.buffer_len = b.length;
    if (!m.buffers[i]) return fail(error, "cannot map a capture buffer"), nullptr;
  }

  // The encoder, and an output buffer big enough for ANY frame (Step 35:
  // too small, and every frame fails for ever).
  esp_h264_enc_cfg_hw_t ecfg = {};
  ecfg.pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY;
  ecfg.gop = uint8_t(c.gop > 255 ? 255 : c.gop);
  ecfg.fps = uint8_t(c.fps);
  ecfg.res.width = uint16_t(c.width);
  ecfg.res.height = uint16_t(c.height);
  ecfg.rc.bitrate = c.bitrate;
  ecfg.rc.qp_min = uint8_t(c.qp_min);
  ecfg.rc.qp_max = uint8_t(c.qp_max);
  if (esp_h264_enc_hw_new(&ecfg, &m.enc) != ESP_H264_ERR_OK) return fail(error, "cannot create the encoder"), nullptr;
  if (esp_h264_enc_hw_get_param_hd(m.enc, &m.param) != ESP_H264_ERR_OK) return fail(error, "encoder parameters"), nullptr;
  m.out_cap = size_t(c.width) * size_t(c.height) * 3 / 2;
  m.out = static_cast<uint8_t*>(heap_caps_aligned_calloc(128, 1, m.out_cap, MALLOC_CAP_SPIRAM));
  if (!m.out) return fail(error, "no PSRAM for the encoder's output"), nullptr;
  if (esp_h264_enc_open(m.enc) != ESP_H264_ERR_OK) return fail(error, "cannot open the encoder"), nullptr;

  // One frame now, to learn the SPS (profile and level) for the SDP.
  if (!cam->start()) return fail(error, "cannot start streaming"), nullptr;
  wr::media::CameraFrame first;
  bool got = false;
  for (int tries = 0; tries < 10 && !got; tries++) got = cam->next_frame(first, true);
  cam->stop();
  if (!got) return fail(error, "no frame from the camera"), nullptr;
  for (size_t i = 0; i + 7 < first.annex_b.size(); i++) {
    const uint8_t* p = first.annex_b.data() + i;
    if (p[0] == 0 && p[1] == 0 && p[2] == 1 && (p[3] & 0x1f) == 7) {  // start code, then the SPS
      char id[8];
      std::snprintf(id, sizeof id, "%02x%02x%02x", unsigned(p[4]), unsigned(p[5]), unsigned(p[6]));
      cam->plid_ = id;
      break;
    }
  }
  if (cam->plid_.empty()) return fail(error, "the first frame has no SPS"), nullptr;
  return cam;
}

bool P4Camera::queue_all() {
  Impl& m = *impl_;
  for (int i = 0; i < kBuffers; i++) {
    if (m.queued[i]) continue;
    v4l2_buffer b = {};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = uint32_t(i);
    if (ioctl(m.fd, VIDIOC_QBUF, &b) != 0) return false;
    m.queued[i] = true;
  }
  return true;
}

bool P4Camera::start() {
  if (streaming_) return true;
  if (!queue_all()) return false;
  int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (ioctl(impl_->fd, VIDIOC_STREAMON, &type) != 0) return false;
  streaming_ = true;
  want_idr_ = true;  // a new stream (a new viewer, or the first) starts with a keyframe
  return true;
}

void P4Camera::stop() {
  if (!streaming_) return;
  int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  ioctl(impl_->fd, VIDIOC_STREAMOFF, &type);  // every buffer comes back to us
  for (bool& q : impl_->queued) q = false;
  streaming_ = false;
}

bool P4Camera::next_frame(wr::media::CameraFrame& out, bool encode) {
  Impl& m = *impl_;
  if (!streaming_) return false;
  v4l2_buffer b = {};
  b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  b.memory = V4L2_MEMORY_MMAP;
  if (ioctl(m.fd, VIDIOC_DQBUF, &b) != 0) return false;  // a timeout (200 ms) or an error
  out.capture_us = esp_timer_get_time();                   // the driver's own stamp is 0
  m.queued[b.index] = false;
  bool ok = true;
  if (encode) {
    // What other threads asked for, applied here: only this thread touches the encoder.
    uint32_t bps = want_bitrate_.exchange(0);
    if (bps) esp_h264_enc_set_bitrate(&m.param->base, bps);
    if (want_idr_.exchange(false)) esp_h264_enc_force_idr(&m.param->base);
    if (color_frames_ % 30 == 0) sample_color(m.buffers[b.index]);  // once a second or so
    color_frames_++;
    esp_h264_enc_in_frame_t in = {};
    in.raw_data.buffer = m.buffers[b.index];
    in.raw_data.len = b.bytesused;
    in.pts = m.pts;
    m.pts += 90000 / uint32_t(cfg_.fps);
    esp_h264_enc_out_frame_t o = {};
    o.raw_data.buffer = m.out;
    o.raw_data.len = uint32_t(m.out_cap);
    int64_t t0 = esp_timer_get_time();
    esp_h264_err_t err = esp_h264_enc_process(m.enc, &in, &o);
    last_encode_us_ = uint32_t(esp_timer_get_time() - t0);
    ok = err == ESP_H264_ERR_OK && o.length > 0;
    if (ok) {
      out.annex_b.assign(m.out, m.out + o.length);
      out.keyframe = o.frame_type == ESP_H264_FRAME_TYPE_IDR;
      // The frame's QP, from its first slice header (Step 27's parser). A
      // P-frame carries no SPS/PPS: they are kept from the last IDR (the
      // first version parsed each frame alone and so saw only the IDRs).
      for (const wr::h264::NalUnit& n : wr::h264::split_annex_b(out.annex_b.data(), out.annex_b.size())) {
        int t = n.type();
        if (t == 7 || t == 8) {
          m.params.add(n);
        } else if (t == 1 || t == 5) {
          if (auto h = wr::h264::parse_slice_header(n, m.params)) {
            int qp = h->qp;
            qp_frames_++, qp_sum_ += qp;
            if (qp < qp_min_) qp_min_ = qp;
            if (qp > qp_max_) qp_max_ = qp;
            if (out.keyframe) idr_qp_ = qp;
          }
          break;  // one slice per frame (Step 35); the first is enough
        }
      }
    }
  }
  if (ioctl(m.fd, VIDIOC_QBUF, &b) == 0) m.queued[b.index] = true;  // back to the camera at once
  return ok;
}

// The average Y, U, V of a picture, from a sparse grid (cheap: ~2000 samples).
// The layout is O_UYY_E_VYY: even lines "U Y Y", odd lines "V Y Y".
void P4Camera::sample_color(const uint8_t* yuv) {
  const int w = cfg_.width, h = cfg_.height, stride = w * 3 / 2;
  uint64_t sy = 0, su = 0, sv = 0, n = 0;
  for (int y = 0; y + 1 < h; y += 24) {
    const uint8_t* even = yuv + size_t(y) * size_t(stride);
    const uint8_t* odd = even + stride;
    for (int x = 0; x < w; x += 48) {
      size_t i = size_t(x / 2) * 3;
      su += even[i], sv += odd[i], sy += even[i + 1];
      n++;
    }
  }
  if (!n) return;
  y_x100_ = uint32_t(sy * 100 / n), u_x100_ = uint32_t(su * 100 / n), v_x100_ = uint32_t(sv * 100 / n);
}

P4Camera::QpWindow P4Camera::take_qp() {
  QpWindow w;
  w.frames = qp_frames_.exchange(0);
  int sum = qp_sum_.exchange(0);
  w.min = qp_min_.exchange(99), w.max = qp_max_.exchange(0);
  w.avg = w.frames ? double(sum) / w.frames : 0;
  w.idr_qp = idr_qp_;
  return w;
}

ColorStats P4Camera::color() const {
  ColorStats c;
  c.y = y_x100_ / 100.0, c.u = u_x100_ / 100.0, c.v = v_x100_ / 100.0;
  c.frames = color_frames_;
  return c;
}

}  // namespace wr_camera
