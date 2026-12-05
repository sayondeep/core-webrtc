// transform_lab — Step 24: spatial compression of one frame, by hand.
//
// Takes one frame (the Step 23 test pattern, or a frame of your own .yuv file),
// runs every 4x4 block through H.264's transform and quantiser at several QPs,
// and shows what each QP costs and what it does to the picture:
//
//   ./build/transform_lab out                  pattern frame 42, QP 10 20 30 40 51
//   ./build/transform_lab --qp 20,30,40 out
//   ./build/transform_lab --input clip.yuv --size 1280x720 --frame 0 out
//   ./build/transform_lab --block 168 80 out   also trace one 4x4 block, stage by stage
//
// Writes, per QP: out_qpNN.yuv (the rebuilt frame, raw I420), out_qpNN.ppm (as a
// picture) and out_qpNN_zoom.ppm (a 64x64 crop enlarged 8x: the 4x4 blocks show).
// Also out_original*.ppm for comparison.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "video/layout.h"
#include "video/pattern.h"
#include "video/spatial.h"

using namespace wr;
using namespace wr::video;

namespace {

bool write_ppm(const std::string& path, const Bytes& rgb, int w, int h) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  std::fprintf(f, "P6\n%d %d\n255\n", w, h);
  std::fwrite(rgb.data(), 1, rgb.size(), f);
  std::fclose(f);
  return true;
}

// A crop of the frame, each pixel drawn as a z x z square (nearest neighbour).
Bytes zoom(const Frame& fr, int x0, int y0, int size, int z) {
  Bytes rgb = i420_to_rgb(fr), out(size_t(size * z) * size_t(size * z) * 3);
  for (int y = 0; y < size * z; y++)
    for (int x = 0; x < size * z; x++) {
      int sx = x0 + x / z, sy = y0 + y / z;
      if (sx >= fr.width) sx = fr.width - 1;
      if (sy >= fr.height) sy = fr.height - 1;
      std::memcpy(&out[3 * (size_t(y) * size_t(size * z) + size_t(x))], &rgb[3 * (size_t(sy) * size_t(fr.width) + size_t(sx))], 3);
    }
  return out;
}

void print_block(const char* title, const Block4& b) {
  std::printf("    %-14s", title);
  for (int r = 0; r < 4; r++) {
    if (r) std::printf("    %-14s", "");
    for (int c = 0; c < 4; c++) std::printf("%6d", b[size_t(r * 4 + c)]);
    std::printf("\n");
  }
}

int usage() {
  std::printf("usage: transform_lab [--qp 10,20,30] [--input f.yuv --size WxH [--frame N]] [--block X Y] out_prefix\n");
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  int w = 640, h = 360, frame_no = 42, bx = -1, by = -1;
  std::string input, prefix;
  std::vector<int> qps = {10, 20, 30, 40, 51};
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--qp" && i + 1 < argc) {
      qps.clear();
      for (char* p = argv[++i]; *p;) {
        qps.push_back(int(std::strtol(p, &p, 10)));
        if (*p == ',') p++;
        else if (*p) return usage();
      }
    } else if (a == "--input" && i + 1 < argc) {
      input = argv[++i];
    } else if (a == "--size" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%dx%d", &w, &h) != 2) return usage();
    } else if (a == "--frame" && i + 1 < argc) {
      frame_no = std::atoi(argv[++i]);
    } else if (a == "--block" && i + 2 < argc) {
      bx = std::atoi(argv[++i]);
      by = std::atoi(argv[++i]);
    } else if (!a.empty() && a[0] != '-') {
      prefix = a;
    } else {
      return usage();
    }
  }
  if (prefix.empty()) return usage();
  for (int q : qps)
    if (q < 0 || q > kMaxQp) return usage();

  Frame in;
  if (input.empty()) {
    in = test_pattern(w, h, frame_no);
  } else {
    size_t n = Frame::size_420(w, h);
    Bytes buf(n);
    FILE* f = std::fopen(input.c_str(), "rb");
    if (!f || std::fseek(f, long(n) * frame_no, SEEK_SET) != 0 || std::fread(buf.data(), 1, n, f) != n) {
      std::printf("cannot read frame %d of %s at %dx%d\n", frame_no, input.c_str(), w, h);
      return 1;
    }
    std::fclose(f);
    from_i420_bytes(buf.data(), n, w, h, in);
  }

  // The zoom window: around the --block position, or around the box edge.
  int zx = bx >= 0 ? bx - 24 : 4 * frame_no - 8, zy = by >= 0 ? by - 24 : (h * 2 / 3 - (h * 2 / 3) / 3) / 2 - 8;
  if (zx < 0) zx = 0;
  if (zy < 0) zy = 0;
  if (zx > w - 64) zx = w - 64 > 0 ? w - 64 : 0;
  if (zy > h - 64) zy = h - 64 > 0 ? h - 64 : 0;
  write_ppm(prefix + "_original.ppm", i420_to_rgb(in), w, h);
  write_ppm(prefix + "_original_zoom.ppm", zoom(in, zx, zy, 64, 8), 512, 512);

  const double raw_bits = double(Frame::size_420(w, h)) * 8;
  std::printf("%dx%d, raw %zu bytes (%.0f kbit). Every 4x4 block: transform, quantise, dequantise, inverse.\n\n", w, h,
              Frame::size_420(w, h), raw_bits / 1000);
  std::printf("  QP  QPc   blocks with   non-zero    estimate     vs raw     PSNR Y   PSNR U   PSNR V\n");
  std::printf("            coefficients    levels      (kbit)\n");
  for (int qp : qps) {
    SpatialResult r = code_spatial(in, qp);
    int blocks = r.y.blocks + r.u.blocks + r.v.blocks, coded = r.y.coded_blocks + r.u.coded_blocks + r.v.coded_blocks;
    auto db = [](double v) { return v > 999 ? std::string("  exact") : std::to_string(v).substr(0, 5) + " dB"; };
    std::printf("  %2d  %2d   %6.1f %%      %8d    %8.1f    %6.1f:1   %s %s %s\n", qp, chroma_qp(qp), 100.0 * coded / blocks,
                r.y.nonzero + r.u.nonzero + r.v.nonzero, double(r.est_bits()) / 1000, raw_bits / double(r.est_bits()),
                db(r.y.psnr).c_str(), db(r.u.psnr).c_str(), db(r.v.psnr).c_str());
    char name[64];
    std::snprintf(name, sizeof name, "_qp%02d", qp);
    Bytes raw = to_i420_bytes(r.rebuilt);
    if (FILE* f = std::fopen((prefix + name + ".yuv").c_str(), "wb")) {
      std::fwrite(raw.data(), 1, raw.size(), f);
      std::fclose(f);
    }
    write_ppm(prefix + name + ".ppm", i420_to_rgb(r.rebuilt), w, h);
    write_ppm(prefix + name + "_zoom.ppm", zoom(r.rebuilt, zx, zy, 64, 8), 512, 512);
  }

  if (bx >= 0 && by >= 0) {
    bx -= bx % 4, by -= by % 4;
    std::printf("\nThe 4x4 Y block at (%d,%d), stage by stage:\n", bx, by);
    for (int qp : qps) {
      BlockTrace t = trace_block(in, bx, by, qp);
      std::printf("\n  QP %d (estimate %d bits; raw 128 bits):\n", qp, t.est_bits);
      if (qp == qps.front()) {
        print_block("pixels", t.pixels);
        print_block("coefficients", t.coefficients);
      }
      print_block("levels (sent)", t.levels);
      print_block("rebuilt", t.rebuilt);
    }
  }
  std::printf("\nwrote %s_qpNN.yuv / .ppm / _zoom.ppm; play one: ffplay -f rawvideo -pixel_format yuv420p -video_size %dx%d %s_qp%02d.yuv\n",
              prefix.c_str(), w, h, prefix.c_str(), qps.back());
  return 0;
}
