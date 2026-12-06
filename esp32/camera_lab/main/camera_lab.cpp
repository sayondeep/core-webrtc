// camera_lab — Step 35: the P4's hardware H.264 encoder and the SC2336 camera,
// measured. No WebRTC: nothing is sent, only learned.
//
// The ❓ rows of webrtc.md's "P4 media pipeline facts" are questions Espressif's
// documentation leaves open; our design depends on the answers. Each
// experiment below answers some of them, with our OWN tools: the Step 27
// analyzer and Step 29 statistics (src/h264, plain C++) run here on the board.
//
//   Part 1 — the encoder, fed by a synthetic picture (no camera needed)
//     E1  1080p30, GOP 30, 4 Mbit/s: profile/level in the SPS, start codes,
//         slices per frame, frame sizes, keyframe ratio, RTP packets, encode time
//     E2  force_idr() mid-stream: does the very next frame become an IDR?
//     E3  set_bitrate() mid-stream, 4 -> 1 -> 4 Mbit/s: how fast does the size
//         follow, do SPS/PPS change?
//     E4  an output buffer too small for a frame: what overflow does
//     E5  other sizes, and the DUAL-stream encoder (1080p + 640x480 together):
//         the time per frame, i.e. the frame rate each can reach
//   Part 2 — the camera: MIPI-CSI -> ISP -> YUV420 -> the same encoder
//     E6  capture alone: frame interval, the buffer's timestamp and sequence
//     E7  capture + encode 10 s at 1080p30: the frame rate reached, encode
//         time, CPU load, a force_idr() as a PLI would cause, the stream analysed
//     E8  the synthetic picture encoded WHILE the camera streams: is the
//         encoder slowed by the shared memory or by the picture?
//
// Then Wi-Fi comes up and the recordings are served for the Mac:
//   http://<P4 IP>/            the list        /report.txt   everything printed
//   http://<P4 IP>/<name>.h264 (h264_info, ffplay)

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "esp_h264_alloc.h"
#include "esp_h264_enc_dual_hw.h"
#include "esp_h264_enc_single_hw.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "linux/videodev2.h"

#include "core/bytes.h"
#include "h264/access_unit.h"
#include "h264/stats.h"
#include "lwip/sockets.h"
#include "wr_board.h"

using namespace wr;

namespace {

// ---- what we keep: the report and the recordings ---------------------------------------------------

std::string report;  // everything printed, served as /report.txt

void say(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  std::fputs(line, stdout);
  report += line;
}

struct Recording {
  std::string name;  // served at /<name>
  Bytes data;
};
std::vector<Recording> recordings;

// ---- buffers the encoder can read: DMA-reachable, cache-line aligned (128 B in PSRAM) -------------

uint8_t* psram_buffer(size_t bytes) {
  return static_cast<uint8_t*>(heap_caps_aligned_calloc(128, 1, bytes, MALLOC_CAP_SPIRAM));
}

// ---- a synthetic picture in the encoder's YUV420 layout ----------------------------------------------
//
// ESP_H264_RAW_FMT_O_UYY_E_VYY — what the ISP delivers, and the only input
// this encoder (hardware v3) takes. Each line is 1.5 bytes per pixel:
//
//     even lines:  U Y Y  U Y Y  U Y Y ...      (one U per 2x2 block)
//     odd  lines:  V Y Y  V Y Y  V Y Y ...      (one V per 2x2 block)
//
// The content gives the encoder real work: a gradient sliding diagonally
// (global motion: every macroblock has a motion vector) and a box of fine
// random texture moving across it (detail that costs bits, like foliage).
void fill_pattern(uint8_t* buf, int w, int h, int n) {
  const int stride = w * 3 / 2;
  const int box = h / 4, bx = (n * 7) % (w - box), by = (n * 3) % (h - box);
  for (int y = 0; y < h; y++) {
    uint8_t* line = buf + size_t(y) * stride;
    const bool even = (y & 1) == 0;
    for (int x = 0; x < w; x += 2) {
      uint8_t* p = line + x / 2 * 3;
      p[0] = even ? uint8_t(64 + x * 128 / w) : uint8_t(64 + y * 128 / h);  // U across, V down
      for (int k = 0; k < 2; k++) {
        int xx = x + k;
        int v = 16 + ((xx + y + 3 * n) & 127);
        if (xx >= bx && xx < bx + box && y >= by && y < by + box) {
          uint32_t hsh = uint32_t(xx - bx) * 2654435761u ^ uint32_t(y - by) * 40503u;
          v = 40 + int((hsh >> 13) % 180);
        }
        p[1 + k] = uint8_t(v);
      }
    }
  }
}

// ---- the hardware encoder, one stream ---------------------------------------------------------------

const char* frame_type_name(esp_h264_frame_type_t t) {
  return t == ESP_H264_FRAME_TYPE_IDR ? "IDR" : t == ESP_H264_FRAME_TYPE_I ? "I" : t == ESP_H264_FRAME_TYPE_P ? "P" : "?";
}

struct Encoded {
  esp_h264_err_t err = ESP_H264_ERR_OK;
  esp_h264_frame_type_t type = ESP_H264_FRAME_TYPE_INVALID;
  size_t bytes = 0;
  int64_t us = 0;  // how long process() took
};

class HwEncoder {
 public:
  bool open(int w, int h, int fps, int gop, uint32_t bitrate, size_t out_cap = 0) {
    esp_h264_enc_cfg_hw_t cfg = {};
    cfg.pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY;
    cfg.gop = uint8_t(gop);
    cfg.fps = uint8_t(fps);
    cfg.res.width = uint16_t(w);
    cfg.res.height = uint16_t(h);
    cfg.rc.bitrate = bitrate;
    cfg.rc.qp_min = 10;  // let the rate control use the whole range
    cfg.rc.qp_max = 45;
    if (esp_h264_enc_hw_new(&cfg, &enc_) != ESP_H264_ERR_OK) return false;
    if (esp_h264_enc_hw_get_param_hd(enc_, &param_) != ESP_H264_ERR_OK) return false;
    out_cap_ = out_cap ? out_cap : size_t(w) * h * 3 / 2;  // a raw frame: never too small
    out_ = psram_buffer(out_cap_);
    return out_ && esp_h264_enc_open(enc_) == ESP_H264_ERR_OK;
  }
  ~HwEncoder() {
    if (enc_) esp_h264_enc_close(enc_), esp_h264_enc_del(enc_);
    if (out_) heap_caps_free(out_);
  }
  Encoded encode(uint8_t* picture, size_t len, uint32_t pts) {
    esp_h264_enc_in_frame_t in = {};
    in.raw_data.buffer = picture;
    in.raw_data.len = uint32_t(len);
    in.pts = pts;
    esp_h264_enc_out_frame_t out = {};
    out.raw_data.buffer = out_;
    out.raw_data.len = uint32_t(out_cap_);
    Encoded e;
    int64_t t0 = esp_timer_get_time();
    e.err = esp_h264_enc_process(enc_, &in, &out);
    e.us = esp_timer_get_time() - t0;
    e.type = out.frame_type;
    e.bytes = e.err == ESP_H264_ERR_OK ? out.length : 0;
    return e;
  }
  const uint8_t* output() const { return out_; }
  esp_h264_enc_param_handle_t param() { return &param_->base; }

 private:
  esp_h264_enc_handle_t enc_ = nullptr;
  esp_h264_enc_param_hw_handle_t param_ = nullptr;
  uint8_t* out_ = nullptr;
  size_t out_cap_ = 0;
};

// ---- analysis with our own tools ----------------------------------------------------------------------

struct Timing {
  int64_t min = INT64_MAX, max = 0, sum = 0;
  int n = 0;
  void add(int64_t v) { min = std::min(min, v), max = std::max(max, v), sum += v, n++; }
  double avg() const { return n ? double(sum) / n : 0; }
};

// What our Step 27/29 analyzer says about a recorded stream.
void analyse(const char* what, const Bytes& stream, double fps) {
  h264::Stream s = h264::analyze(stream.data(), stream.size());
  h264::StreamStats st = h264::stream_stats(s, h264::kDefaultRtpPayload, fps);
  say("  [%s] %zu bytes, %zu access units, %zu errors\n", what, stream.size(), s.units.size(), s.errors.size());
  for (size_t i = 0; i < s.errors.size() && i < 3; i++) say("      error: %s\n", s.errors[i].c_str());
  // Start codes: what precedes the first NAL unit, and is it the same everywhere?
  int sc3 = 0, sc4 = 0;
  for (const h264::AccessUnit& au : s.units)
    for (const h264::NalUnit& n : au.nals) (n.start_code == 4 ? sc4 : sc3)++;
  say("      start codes: %d of 4 bytes, %d of 3 bytes (Annex B)\n", sc4, sc3);
  for (const auto& [id, sps] : s.params.sps) {
    say("      SPS %d: profile_idc %d, constraint flags 0x%02x, level_idc %d -> SDP profile-level-id %02x%02x%02x\n", id,
        sps.profile_idc, sps.constraint_flags, sps.level_idc, sps.profile_idc, sps.constraint_flags, sps.level_idc);
    say("             %dx%d (coded %dx%d), frame_num %d bits, POC type %d, %d reference frame(s), VUI %s",
        sps.width(), sps.height(), sps.coded_width(), sps.coded_height(), sps.log2_max_frame_num, sps.poc_type,
        sps.max_num_ref_frames, sps.vui_present ? "yes" : "no");
    if (sps.vui_present && sps.vui.time_scale) say(" (time_scale %u / 2 x %u)", unsigned(sps.vui.time_scale), unsigned(sps.vui.num_units_in_tick));
    say("\n");
  }
  for (const auto& [id, pps] : s.params.pps) say("      PPS %d: entropy %s\n", id, pps.cabac ? "CABAC" : "CAVLC");
  // NAL unit types seen, and the largest single NAL unit (FU-A pieces).
  int types[32] = {};
  size_t biggest_nal = 0;
  for (const h264::AccessUnit& au : s.units)
    for (const h264::NalUnit& n : au.nals) types[n.type() & 31]++, biggest_nal = std::max(biggest_nal, n.size);
  say("      NAL types:");
  for (int t = 0; t < 32; t++)
    if (types[t]) say(" %d=%s x%d", t, h264::nal_type_name(t), types[t]);
  say("\n      slices per frame: max %d; largest NAL unit %zu bytes (%zu FU-A pieces)\n", st.max_slices, biggest_nal,
      (biggest_nal + 1176) / 1177);
  say("      %d frames, %.1f s, %.0f kbit/s average, %.0f kbit/s peak second; %d keyframes every %.1f frames\n",
      int(st.frames.size()), st.seconds, st.avg_kbps, st.peak_kbps, st.keyframes, st.keyframe_interval);
  say("      keyframe %.0f bytes, other %.0f bytes: ratio %.1f; largest frame %zu bytes\n", st.avg_keyframe, st.avg_other,
      st.keyframe_ratio(), st.largest_frame);
  say("      RTP packets (1178-byte payload): %.1f per frame on average, %d at most\n", st.avg_packets, st.max_packets);
}

// CPU idle time per core, from FreeRTOS's run-time counters (the IDLE tasks).
struct IdleSample {
  uint32_t idle[2] = {0, 0};
  uint32_t total = 0;
};
IdleSample sample_idle() {
  IdleSample s;
  UBaseType_t n = uxTaskGetNumberOfTasks();
  std::vector<TaskStatus_t> tasks(n + 4);
  configRUN_TIME_COUNTER_TYPE total = 0;
  n = uxTaskGetSystemState(tasks.data(), UBaseType_t(tasks.size()), &total);
  s.total = uint32_t(total);
  for (UBaseType_t i = 0; i < n; i++) {
    if (std::strcmp(tasks[i].pcTaskName, "IDLE0") == 0) s.idle[0] = uint32_t(tasks[i].ulRunTimeCounter);
    if (std::strcmp(tasks[i].pcTaskName, "IDLE1") == 0) s.idle[1] = uint32_t(tasks[i].ulRunTimeCounter);
  }
  return s;
}
void say_cpu(const IdleSample& a, const IdleSample& b) {
  // The run-time counter is per core; `total` is time (per core) since boot.
  double dt = double(b.total - a.total);
  if (dt <= 0) return;
  say("      CPU busy: core 0 %.0f %%, core 1 %.0f %%\n", 100.0 * (1 - (b.idle[0] - a.idle[0]) / dt),
      100.0 * (1 - (b.idle[1] - a.idle[1]) / dt));
}

// ================================================================== Part 1: the encoder ================

constexpr int W = 1920, H = 1080, FPS = 30;
constexpr size_t kFrameBytes = size_t(W) * H * 3 / 2;

void e1_e2_baseline_and_force_idr(uint8_t* pic) {
  say("\nE1 + E2  1080p30, GOP 30, 4 Mbit/s, 120 frames; force_idr() before frame 45 and frame 100\n");
  HwEncoder enc;
  if (!enc.open(W, H, FPS, 30, 4'000'000)) return say("  cannot open the encoder\n");
  Recording rec{"pattern_1080p.h264", {}};
  Timing enc_t, draw_t;
  std::string types;
  for (int n = 0; n < 120; n++) {
    int64_t t0 = esp_timer_get_time();
    fill_pattern(pic, W, H, n);
    draw_t.add(esp_timer_get_time() - t0);
    if (n == 45 || n == 100) {
      esp_h264_err_t r = esp_h264_enc_force_idr(enc.param());
      if (r != ESP_H264_ERR_OK) say("  force_idr: error %d\n", int(r));
    }
    Encoded e = enc.encode(pic, kFrameBytes, uint32_t(n * 3000));
    if (e.err != ESP_H264_ERR_OK) say("  frame %d: error %d\n", n, int(e.err));
    enc_t.add(e.us);
    rec.data.insert(rec.data.end(), enc.output(), enc.output() + e.bytes);
    if (e.type != ESP_H264_FRAME_TYPE_P) {
      char b[48];
      std::snprintf(b, sizeof b, " %d:%s", n, frame_type_name(e.type));
      types += b;
    }
    if (n == 0) {
      const uint8_t* o = enc.output();
      say("  first bytes of frame 0: %02x %02x %02x %02x %02x ...\n", o[0], o[1], o[2], o[3], o[4]);
    }
  }
  say("  non-P frames (index:type):%s\n", types.c_str());
  say("  -> force_idr() before 45 and 100: an IDR exactly there means \"the very next frame\"\n");
  say("  encode time per 1080p frame: min %.1f / avg %.1f / max %.1f ms  (-> at most %.0f frames/s)\n", enc_t.min / 1e3,
      enc_t.avg() / 1e3, enc_t.max / 1e3, 1e6 / enc_t.avg());
  say("  (drawing the synthetic picture in software: %.1f ms, not part of the encode)\n", draw_t.avg() / 1e3);
  analyse("E1", rec.data, FPS);
  recordings.push_back(std::move(rec));
}

void e3_bitrate_change(uint8_t* pic) {
  say("\nE3  set_bitrate() mid-stream: 4 Mbit/s, at frame 60 -> 1 Mbit/s, at frame 120 -> 4 Mbit/s (GOP 30)\n");
  HwEncoder enc;
  if (!enc.open(W, H, FPS, 30, 4'000'000)) return say("  cannot open the encoder\n");
  Recording rec{"bitrate_4_1_4.h264", {}};
  std::vector<size_t> sizes;
  std::vector<Bytes> sps_seen;
  for (int n = 0; n < 180; n++) {
    fill_pattern(pic, W, H, n);
    if (n == 60) esp_h264_enc_set_bitrate(enc.param(), 1'000'000);
    if (n == 120) esp_h264_enc_set_bitrate(enc.param(), 4'000'000);
    Encoded e = enc.encode(pic, kFrameBytes, uint32_t(n * 3000));
    sizes.push_back(e.bytes);
    rec.data.insert(rec.data.end(), enc.output(), enc.output() + e.bytes);
  }
  // kbit/s per 15-frame window (half a second): how fast does it follow?
  say("  kbit/s per half second:");
  for (size_t w = 0; w + 15 <= sizes.size(); w += 15) {
    size_t b = 0;
    for (size_t i = w; i < w + 15; i++) b += sizes[i];
    say("%s%.0f", w == 60 || w == 120 ? " |" : " ", b * 8.0 / 0.5 / 1000);
  }
  say("\n  first frames after the change (bytes): ");
  for (int i = 58; i < 66; i++) say("%d:%zu ", i, sizes[size_t(i)]);
  say("\n");
  // Did the SPS / PPS change with the bitrate?
  h264::Stream s = h264::analyze(rec.data.data(), rec.data.size());
  std::vector<Bytes> distinct;
  for (const h264::AccessUnit& au : s.units)
    for (const h264::NalUnit& n : au.nals)
      if (n.type() == 7 || n.type() == 8) {
        Bytes b(n.data, n.data + n.size);
        if (std::find(distinct.begin(), distinct.end(), b) == distinct.end()) distinct.push_back(b);
      }
  say("  distinct SPS/PPS units in the whole stream: %zu (2 = unchanged by the bitrate change)\n", distinct.size());
  analyse("E3", rec.data, FPS);
  recordings.push_back(std::move(rec));
}

void e4_overflow(uint8_t* pic) {
  say("\nE4  output buffer of 20 kB at 1080p (a keyframe is far bigger): what does overflow do?\n");
  HwEncoder enc;
  if (!enc.open(W, H, FPS, 30, 4'000'000, 20 * 1024)) return say("  cannot open the encoder\n");
  for (int n = 0; n < 12; n++) {
    fill_pattern(pic, W, H, n);
    Encoded e = enc.encode(pic, kFrameBytes, uint32_t(n * 3000));
    say("  frame %2d: %s, %s, %zu bytes\n", n, e.err == ESP_H264_ERR_OK ? "ok" : e.err == ESP_H264_ERR_OVERFLOW ? "OVERFLOW" : "error",
        frame_type_name(e.type), e.bytes);
  }
}

void e5_sizes_and_dual(uint8_t* pic) {
  say("\nE5  encode time by size, and the DUAL encoder (two streams from one source)\n");
  struct Size {
    int w, h;
  } sizes[] = {{1920, 1080}, {1280, 720}, {640, 480}};
  for (const Size& sz : sizes) {
    HwEncoder enc;
    if (!enc.open(sz.w, sz.h, FPS, 30, 2'000'000)) {
      say("  %dx%d: cannot open\n", sz.w, sz.h);
      continue;
    }
    Timing t;
    for (int n = 0; n < 30; n++) {
      fill_pattern(pic, sz.w, sz.h, n);
      t.add(enc.encode(pic, size_t(sz.w) * sz.h * 3 / 2, uint32_t(n * 3000)).us);
    }
    say("  single %4dx%-4d: %.1f ms per frame (-> %.0f frames/s), %.1f Mpixel/s\n", sz.w, sz.h, t.avg() / 1e3,
        1e6 / t.avg(), sz.w * sz.h / t.avg());
  }
  // Dual: 1080p + 640x480, the same GOP and fps (the encoder requires it).
  uint8_t* small = psram_buffer(640 * 480 * 3 / 2);
  esp_h264_enc_cfg_dual_hw_t cfg = {};
  for (esp_h264_enc_cfg_t* c : {&cfg.cfg0, &cfg.cfg1}) {
    c->pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY;
    c->gop = 30;
    c->fps = FPS;
    c->rc.qp_min = 10;
    c->rc.qp_max = 45;
  }
  cfg.cfg0.res = {1920, 1080};
  cfg.cfg0.rc.bitrate = 4'000'000;
  cfg.cfg1.res = {640, 480};
  cfg.cfg1.rc.bitrate = 800'000;
  esp_h264_enc_dual_handle_t dual = nullptr;
  if (!small || esp_h264_enc_dual_hw_new(&cfg, &dual) != ESP_H264_ERR_OK || esp_h264_enc_dual_open(dual) != ESP_H264_ERR_OK) {
    say("  dual: cannot open\n");
  } else {
    uint8_t* out0 = psram_buffer(kFrameBytes);
    uint8_t* out1 = psram_buffer(640 * 480 * 3 / 2);
    Recording r0{"dual_1080p.h264", {}}, r1{"dual_480p.h264", {}};
    Timing t;
    int errors = 0;
    for (int n = 0; n < 60; n++) {
      fill_pattern(pic, 1920, 1080, n);
      fill_pattern(small, 640, 480, n);  // (a real camera would scale the same picture)
      esp_h264_enc_in_frame_t in0 = {}, in1 = {};
      in0.raw_data = {pic, uint32_t(kFrameBytes)};
      in1.raw_data = {small, uint32_t(640 * 480 * 3 / 2)};
      in0.pts = in1.pts = uint32_t(n * 3000);
      esp_h264_enc_out_frame_t o0 = {}, o1 = {};
      o0.raw_data = {out0, uint32_t(kFrameBytes)};
      o1.raw_data = {out1, uint32_t(640 * 480 * 3 / 2)};
      esp_h264_enc_in_frame_t* ins[2] = {&in0, &in1};
      esp_h264_enc_out_frame_t* outs[2] = {&o0, &o1};
      int64_t t0 = esp_timer_get_time();
      esp_h264_err_t err = esp_h264_enc_dual_process(dual, ins, outs);
      t.add(esp_timer_get_time() - t0);
      if (err != ESP_H264_ERR_OK) {
        errors++;
        continue;
      }
      r0.data.insert(r0.data.end(), out0, out0 + o0.length);
      r1.data.insert(r1.data.end(), out1, out1 + o1.length);
    }
    say("  dual 1080p + 640x480: %.1f ms per frame pair (-> %.0f pairs/s), %d errors\n", t.avg() / 1e3, 1e6 / t.avg(), errors);
    analyse("dual 1080p", r0.data, FPS);
    analyse("dual 480p", r1.data, FPS);
    recordings.push_back(std::move(r0));
    recordings.push_back(std::move(r1));
    esp_h264_enc_dual_close(dual);
    esp_h264_enc_dual_del(dual);
    heap_caps_free(out0);
    heap_caps_free(out1);
  }
  heap_caps_free(small);
}

// ================================================================== Part 2: the camera =================

// The P4 + C5 core board's camera connector, as on Espressif's P4 boards:
// SCCB (the sensor's I2C) on GPIO 8 (SCL) and 7 (SDA), no reset or power-down
// pin wired. The sensor answers with its chip ID, or the pins are wrong.
constexpr gpio_num_t kSccbScl = GPIO_NUM_8, kSccbSda = GPIO_NUM_7;
constexpr int kBuffers = 3;

// The sensor's exposure and gain right now (set by the ISP's auto exposure, if it runs).
void say_exposure(int fd, const char* when) {
  v4l2_control c = {};
  c.id = V4L2_CID_EXPOSURE_ABSOLUTE;
  long exposure = ioctl(fd, VIDIOC_G_CTRL, &c) == 0 ? long(c.value) : -1;
  c = {};
  c.id = V4L2_CID_GAIN;
  long gain = ioctl(fd, VIDIOC_G_CTRL, &c) == 0 ? long(c.value) : -1;
  c = {};
  c.id = V4L2_CID_ANALOGUE_GAIN;
  long again = ioctl(fd, VIDIOC_G_CTRL, &c) == 0 ? long(c.value) : -1;
  say("  %s: exposure %ld, gain %ld, analogue gain %ld  (-1: control not offered)\n", when, exposure, gain, again);
}

void part2_camera(uint8_t* pic, Bytes camera_buffer) {
  say("\n==== Part 2: the camera (SC2336 -> MIPI-CSI -> ISP -> YUV420) ====\n");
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
  esp_log_level_set("*", ESP_LOG_INFO);  // the drivers' own account of the start: sensor, ISP, auto exposure
  esp_err_t err = esp_video_init(&vcfg);
  if (err != ESP_OK) return say("  esp_video_init failed: %s (no sensor found on SCL %d / SDA %d?)\n", esp_err_to_name(err), kSccbScl, kSccbSda);

  int fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
  if (fd < 0) return say("  cannot open %s\n", ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
  v4l2_capability cap = {};
  ioctl(fd, VIDIOC_QUERYCAP, &cap);
  say("  %s: driver \"%s\", card \"%s\"\n", ESP_VIDEO_MIPI_CSI_DEVICE_NAME, (const char*)cap.driver, (const char*)cap.card);
  v4l2_format fmt = {};
  fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  ioctl(fd, VIDIOC_G_FMT, &fmt);
  say("  sensor's current format: %ux%u, fourcc %.4s\n", unsigned(fmt.fmt.pix.width), unsigned(fmt.fmt.pix.height),
      (const char*)&fmt.fmt.pix.pixelformat);
  fmt.fmt.pix.width = W;
  fmt.fmt.pix.height = H;
  fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;  // from the ISP: the encoder's O_UYY_E_VYY layout
  if (ioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
    close(fd);
    return say("  cannot set 1920x1080 YUV420\n");
  }
  v4l2_requestbuffers req = {};
  req.count = kBuffers;
  req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  req.memory = V4L2_MEMORY_MMAP;
  ioctl(fd, VIDIOC_REQBUFS, &req);
  uint8_t* buffers[kBuffers] = {};
  size_t buffer_len = 0;
  for (int i = 0; i < kBuffers; i++) {
    v4l2_buffer b = {};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = i;
    ioctl(fd, VIDIOC_QUERYBUF, &b);
    buffers[i] = static_cast<uint8_t*>(mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset));
    buffer_len = b.length;
    ioctl(fd, VIDIOC_QBUF, &b);
  }
  say("  %d capture buffers of %zu bytes (driver-allocated, DMA-reachable: the encoder reads them directly)\n", kBuffers, buffer_len);
  int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
    close(fd);
    return say("  STREAMON failed\n");
  }

  auto dequeue = [&](v4l2_buffer& b) {
    b = {};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    return ioctl(fd, VIDIOC_DQBUF, &b) == 0;
  };

  esp_log_level_set("*", ESP_LOG_WARN);

  // ---- E6: capture alone, 60 frames (the auto exposure settles meanwhile) ----
  say("\nE6  capture alone, 60 frames\n");
  say_exposure(fd, "before the first frame");
  Timing interval;
  int64_t last = 0;
  for (int n = 0; n < 60; n++) {
    v4l2_buffer b;
    if (!dequeue(b)) break;
    int64_t now = esp_timer_get_time();
    if (n < 3 || n == 59)
      say("  frame %2d at esp_timer %lld us: buffer timestamp %lld.%06ld s, sequence %u, %u bytes, flags 0x%x\n", n,
          (long long)now, (long long)b.timestamp.tv_sec, long(b.timestamp.tv_usec), unsigned(b.sequence),
          unsigned(b.bytesused), unsigned(b.flags));
    if (n > 0) interval.add(now - last);
    last = now;
    ioctl(fd, VIDIOC_QBUF, &b);
  }
  say_exposure(fd, "after 60 frames (2 s)");
  say("  frame interval (our clock at DQBUF): min %.1f / avg %.2f / max %.1f ms -> %.2f frames/s\n", interval.min / 1e3,
      interval.avg() / 1e3, interval.max / 1e3, 1e6 / interval.avg());

  // ---- E7: capture + encode, 10 s at 1080p30 ----
  say("\nE7  capture + hardware encode, 300 frames at 1080p30, 4 Mbit/s, GOP 30; force_idr() at frame 165\n");
  {
    HwEncoder enc;
    if (!enc.open(W, H, FPS, 30, 4'000'000)) {
      say("  cannot open the encoder\n");
    } else {
      // The buffer reserved at boot, while the PSRAM was still in one piece:
      // a 6 MB block cannot be found any more after Part 1 (an allocation
      // that fails throws, and with exceptions off that is abort()).
      Recording rec{"camera_1080p.h264", std::move(camera_buffer)};
      bool full = false;
      Timing enc_t, wait_t;
      int errors = 0;
      std::string types;
      IdleSample cpu0 = sample_idle();
      int64_t t_start = esp_timer_get_time();
      int frames = 0;
      for (int n = 0; n < 300; n++) {
        int64_t t0 = esp_timer_get_time();
        v4l2_buffer b;
        if (!dequeue(b)) break;
        wait_t.add(esp_timer_get_time() - t0);  // how long we waited for the camera
        if (n == 165) esp_h264_enc_force_idr(enc.param());  // what a PLI will do (Step 37)
        Encoded e = enc.encode(buffers[b.index], b.bytesused, uint32_t(n * 3000));
        ioctl(fd, VIDIOC_QBUF, &b);  // the buffer back to the camera as soon as it is encoded
        frames++;
        if (e.err != ESP_H264_ERR_OK) {
          errors++;
          continue;
        }
        enc_t.add(e.us);
        if (rec.data.size() + e.bytes > rec.data.capacity()) full = true;  // never grow: stop recording
        if (!full) rec.data.insert(rec.data.end(), enc.output(), enc.output() + e.bytes);
        if (e.type != ESP_H264_FRAME_TYPE_P) {
          char t[24];
          std::snprintf(t, sizeof t, " %d:%s", n, frame_type_name(e.type));
          types += t;
        }
      }
      double secs = (esp_timer_get_time() - t_start) / 1e6;
      IdleSample cpu1 = sample_idle();
      say("  %d frames in %.2f s = %.1f frames/s; encode time min %.1f / avg %.1f / max %.1f ms; waited for the camera avg %.1f ms\n",
          frames, secs, frames / secs, enc_t.min / 1e3, enc_t.avg() / 1e3, enc_t.max / 1e3, wait_t.avg() / 1e3);
      say("  (the camera's buffer stamp is not usable as a capture time, see E6: latency here = DQBUF -> encoded = the encode time)\n");
      say("  %d encoder errors; non-P frames:%s%s\n", errors, types.c_str(), full ? " (recording buffer full: stopped early)" : "");
      say_cpu(cpu0, cpu1);
      analyse("E7 camera", rec.data, FPS);
      recordings.push_back(std::move(rec));

    // ---- E8: is the encoder slower because the camera runs (memory) or because of the picture? ----
    say("\nE8  the synthetic picture encoded while the camera streams in the background (PSRAM shared with the ISP)\n");
    {
      struct Spin {
        int fd;
        std::atomic<bool> run{true};
        std::atomic<int> frames{0};
        std::atomic<TaskHandle_t> task{nullptr};
      } spin;
      spin.fd = fd;
      xTaskCreatePinnedToCore(
          [](void* arg) {
            Spin* sp = static_cast<Spin*>(arg);
            while (sp->run) {
              v4l2_buffer b = {};
              b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
              b.memory = V4L2_MEMORY_MMAP;
              if (ioctl(sp->fd, VIDIOC_DQBUF, &b) == 0) ioctl(sp->fd, VIDIOC_QBUF, &b), sp->frames++;
            }
            sp->task = nullptr;
            vTaskDelete(nullptr);
          },
          "cam_spin", 4096, &spin, 5, nullptr, 1);
      spin.task = reinterpret_cast<TaskHandle_t>(1);  // running (the task clears it when it ends)
      // Part 1's picture buffer (a new 3 MB block may not be found any more
      // once the recordings fill the PSRAM). E7's encoder, reused: a second 1080p encoder cannot be opened after
      // the first is closed (esp_h264 1.4.1 runs out of internal memory then:
      // "No memory for parameter handle" — see the report).
      if (pic) {
        Timing t;
        for (int n = 0; n < 30; n++) {
          fill_pattern(pic, W, H, n);
          t.add(enc.encode(pic, kFrameBytes, uint32_t(n * 3000)).us);
        }
        say("  synthetic 1080p with the camera running: %.1f ms per frame (alone, E1: ~33.6 ms); camera delivered %d frames meanwhile\n",
            t.avg() / 1e3, int(spin.frames));
      }
      spin.run = false;
      while (spin.task) vTaskDelay(1);
    }
    }
  }


  ioctl(fd, VIDIOC_STREAMOFF, &type);
  for (int i = 0; i < kBuffers; i++) munmap(buffers[i], buffer_len);
  close(fd);
  esp_video_deinit();  // the capture buffers (9 MB of PSRAM) back for Part 1
}

// ================================================================== serve the results ==================
//
// A minimal blocking HTTP/1.0 server: one request per connection, the body
// sent straight from the recording's buffer. (The stack's own web server
// builds the whole response in memory, two or three copies of it: fine for a
// page, not for a 5 MB recording on a board with 16 MB of PSRAM left.)

bool send_all(int s, const uint8_t* p, size_t n) {
  while (n > 0) {
    int k = send(s, p, n > 16384 ? 16384 : n, 0);
    if (k <= 0) return false;
    p += k, n -= size_t(k);
  }
  return true;
}

void serve_forever() {
  int ls = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(80);
  if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(ls, 2) != 0) return say("cannot listen on port 80\n");
  for (;;) {
    int c = accept(ls, nullptr, nullptr);
    if (c < 0) continue;
    // One connection at a time, so never wait on it for ever: a browser opens
    // spare connections and sends nothing on them (the first version hung on
    // one, and every download after it stalled), and a client may vanish
    // mid-download.
    timeval rx = {2, 0}, tx = {10, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rx, sizeof rx);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tx, sizeof tx);
    char req[512] = {};
    if (recv(c, req, sizeof req - 1, 0) <= 0) {
      close(c);
      continue;
    }
    std::string path;
    if (std::strncmp(req, "GET ", 4) == 0) path.assign(req + 4, strcspn(req + 4, " \r\n"));
    const uint8_t* body = nullptr;
    size_t len = 0;
    std::string text, ctype = "text/plain";
    if (path == "/report.txt") {
      body = reinterpret_cast<const uint8_t*>(report.data()), len = report.size();
    } else {
      for (const Recording& r : recordings)
        if (path == "/" + r.name) body = r.data.data(), len = r.data.size(), ctype = "video/h264";
      if (!body) {
        text = "Step 35 camera lab: recordings\n\n";
        for (const Recording& r : recordings) text += "  /" + r.name + "  (" + std::to_string(r.data.size()) + " bytes)\n";
        text += "  /report.txt\n";
        body = reinterpret_cast<const uint8_t*>(text.data()), len = text.size();
      }
    }
    char head[160];
    int hn = std::snprintf(head, sizeof head, "HTTP/1.0 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                           ctype.c_str(), len);
    if (send_all(c, reinterpret_cast<const uint8_t*>(head), size_t(hn))) send_all(c, body, len);
    close(c);
  }
}

}  // namespace

extern "C" void app_main() {
  esp_log_level_set("*", ESP_LOG_WARN);  // the drivers' chatter would bury the results
  say("internal RAM free %u bytes (largest block %u)\n", unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
      unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
  say("\n==== Step 35 camera lab: the P4's hardware H.264 encoder and the SC2336 ====\n");
  say("free: %u bytes PSRAM, %u bytes internal\n", unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
      unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));

  // The camera first, while the PSRAM is still in one piece: its three 3 MB
  // capture buffers, a 6 MB recording and the encoder's own buffers all need
  // large contiguous blocks. (Run after Part 1, the encoder could no longer
  // be opened: 26 MB free, but in pieces.)
  uint8_t* pic = psram_buffer(kFrameBytes);  // E8 and Part 1's synthetic picture
  if (!pic) return say("no PSRAM for a 1080p picture\n");
  Bytes camera_buffer;
  camera_buffer.reserve(6 * 1024 * 1024);  // E7's recording
  part2_camera(pic, std::move(camera_buffer));
  say("internal RAM free after Part 2: %u bytes (largest block %u); PSRAM free %u (largest block %u)\n",
      unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)), unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
      unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)), unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));

  say("\n==== Part 1: the encoder, fed by a synthetic picture ====\n");
  e1_e2_baseline_and_force_idr(pic);
  e3_bitrate_change(pic);
  e4_overflow(pic);
  e5_sizes_and_dual(pic);

  heap_caps_free(pic);

  say("\n==== done; free PSRAM %u bytes ====\n", unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));

  // Wi-Fi last: the experiments above ran without the radio's load.
  std::string ip = wr_board::wifi_connect();
  if (ip.empty()) return say("no Wi-Fi: the recordings cannot be downloaded\n");
  std::printf("\nRecordings: http://%s/   (report: http://%s/report.txt)\nCAMERA_LAB_READY\n", ip.c_str(), ip.c_str());
  serve_forever();
}
