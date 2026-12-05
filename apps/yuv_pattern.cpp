// yuv_pattern — Step 23: raw video by hand. Writes the moving test pattern as
// raw YUV 4:2:0 frames, one after another, nothing else in the file: no
// header, no size, no frame rate. Whoever reads a .yuv file must be TOLD those.
//
//   ./build/yuv_pattern out.yuv                      640x360, 90 frames (3 s), I420
//   ./build/yuv_pattern --size 1920x1080 --frames 60 out.yuv
//   ./build/yuv_pattern --format nv12 out_nv12.yuv   (also: yv12, p4 = O_UYY_E_VYY)
//   ./build/yuv_pattern --ppm 42 frame42.ppm         one frame as a picture, via
//                                                    our own YUV -> RGB (macOS Preview opens it)
//
// Play it (ffmpeg's player; brew install ffmpeg):
//
//   ffplay -f rawvideo -pixel_format yuv420p -video_size 640x360 -framerate 30 out.yuv
//
// -pixel_format names the layout: yuv420p (= I420), nv12, yv12. ffmpeg has no
// name for the P4's O_UYY_E_VYY: that one is only for the encoder.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "video/frame.h"
#include "video/layout.h"
#include "video/pattern.h"

using namespace wr;
using namespace wr::video;

static int usage() {
  std::printf("usage: yuv_pattern [--size WxH] [--frames N] [--fps F] [--format i420|nv12|yv12|p4] out.yuv\n"
              "       yuv_pattern [--size WxH] --ppm N out.ppm\n");
  return 1;
}

int main(int argc, char** argv) {
  int w = 640, h = 360, frames = 90, fps = 30, ppm_frame = -1;
  std::string format = "i420", out;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--size" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%dx%d", &w, &h) != 2 || w <= 0 || h <= 0) return usage();
    } else if (a == "--frames" && i + 1 < argc) {
      frames = std::atoi(argv[++i]);
    } else if (a == "--fps" && i + 1 < argc) {
      fps = std::atoi(argv[++i]);
    } else if (a == "--format" && i + 1 < argc) {
      format = argv[++i];
    } else if (a == "--ppm" && i + 1 < argc) {
      ppm_frame = std::atoi(argv[++i]);
    } else if (!a.empty() && a[0] != '-') {
      out = a;
    } else {
      return usage();
    }
  }
  if (out.empty() || fps <= 0 || frames <= 0) return usage();
  FILE* f = std::fopen(out.c_str(), "wb");
  if (!f) {
    std::printf("cannot write %s\n", out.c_str());
    return 1;
  }

  if (ppm_frame >= 0) {  // one frame, through YUV and back, as a PPM picture
    Bytes rgb = i420_to_rgb(test_pattern(w, h, ppm_frame));
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    std::fwrite(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
    std::printf("frame %d -> YUV 4:2:0 -> RGB: %s (%dx%d)\n", ppm_frame, out.c_str(), w, h);
    return 0;
  }

  if (format == "p4" && (w % 2 || h % 2)) {
    std::printf("O_UYY_E_VYY needs an even width and height\n");
    return 1;
  }
  size_t frame_bytes = Frame::size_420(w, h);
  for (int n = 0; n < frames; n++) {
    Frame fr = test_pattern(w, h, n);
    Bytes b = format == "nv12"   ? to_nv12_bytes(fr)
              : format == "yv12" ? to_yv12_bytes(fr)
              : format == "p4"   ? to_o_uyy_e_vyy_bytes(fr)
                                 : to_i420_bytes(fr);
    std::fwrite(b.data(), 1, b.size(), f);
  }
  std::fclose(f);

  double bytes_per_s = double(frame_bytes) * fps;
  std::printf("%d frames of %dx%d, YUV 4:2:0 (%s): %zu bytes each = %d x %d x 1.5\n", frames, w, h, format.c_str(),
              frame_bytes, w, h);
  std::printf("file: %s, %zu bytes\n", out.c_str(), frame_bytes * size_t(frames));
  std::printf("raw at %d fps: %.1f Mbit/s (a WebRTC stream of 4 Mbit/s is %.0f times smaller)\n", fps,
              bytes_per_s * 8 / 1e6, bytes_per_s * 8 / 4e6);
  const char* pix = format == "nv12" ? "nv12" : format == "yv12" ? "yv12" : "yuv420p";
  if (format == "p4")
    std::printf("O_UYY_E_VYY is the P4 encoder's input; no player reads it\n");
  else
    std::printf("play: ffplay -f rawvideo -pixel_format %s -video_size %dx%d -framerate %d %s\n", pix, w, h, fps,
                out.c_str());
  return 0;
}
