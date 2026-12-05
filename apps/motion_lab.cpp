// motion_lab — Step 25: temporal compression by hand. Motion search, I and P
// frames, a GOP, and what one lost macroblock does.
//
//   ./build/motion_lab out                       30 frames of the test pattern, GOP 10, QP 28
//   ./build/motion_lab --frames 60 --gop 30 --qp 32 out
//   ./build/motion_lab --input clip.yuv --size 1280x720 out
//   ./build/motion_lab --drop 0 2 6 out          lose macroblock (col 2, row 6) of frame 0: on the box
//   ./build/motion_lab --drop 3 10 6 out         ... of frame 3, in a still bar: concealment hides it
//   ./build/motion_lab --drift out               an encoder that predicts from the ORIGINAL
//   ./build/motion_lab --show 5 out              draw frame 5's vectors and residual
//
// Writes:
//   out_rebuilt.yuv      what a decoder shows (raw I420; ffplay command printed)
//   out_vectors.ppm      the --show frame, darkened, with each macroblock's vector
//   out_prediction.ppm   that frame as predicted from the previous one (vectors only)
//   out_residual.ppm     |source - prediction| x 4: what is left to send
//   with --drop:  out_damaged.yuv (the decoder's video after the loss) and
//                 out_damage.yuv  (|damaged - clean| x 8: the error alone)
//   with --drift: out_drift.yuv   (what the decoder shows from the drifting encoder)

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "video/layout.h"
#include "video/motion.h"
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

void append_yuv(FILE* f, const Frame& fr) {
  if (!f) return;
  Bytes raw = to_i420_bytes(fr);
  std::fwrite(raw.data(), 1, raw.size(), f);
}

// |a - b| * gain as a grey picture (no colour): the error alone.
Frame difference(const Frame& a, const Frame& b, int gain) {
  Frame d = Frame::make(a.width, a.height);
  for (size_t i = 0; i < a.y.size(); i++) {
    int v = std::abs(int(a.y[i]) - int(b.y[i])) * gain;
    d.y[i] = uint8_t(v > 235 ? 235 : 16 + v * 219 / 235);
  }
  return d;  // U = V = 128
}

struct Rgb8 {
  uint8_t r, g, b;
};
void dot(Bytes& rgb, int w, int h, int x, int y, Rgb8 c) {
  if (x < 0 || y < 0 || x >= w || y >= h) return;
  uint8_t* p = &rgb[3 * (size_t(y) * size_t(w) + size_t(x))];
  p[0] = c.r, p[1] = c.g, p[2] = c.b;
}
void line(Bytes& rgb, int w, int h, int x0, int y0, int x1, int y1, Rgb8 c) {
  int n = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
  for (int i = 0; i <= n; i++)
    dot(rgb, w, h, x0 + (n ? (x1 - x0) * i / n : 0), y0 + (n ? (y1 - y0) * i / n : 0), c);
}

// The picture, darkened, with a green dot per macroblock centre and a red line
// to where its prediction was taken from (scaled x2 so 4-pixel vectors show).
Bytes draw_vectors(const Frame& fr, const EncodedFrame& coded) {
  Frame dark = fr;
  for (auto& v : dark.y) v = uint8_t(16 + (v - 16) / 2);
  Bytes rgb = i420_to_rgb(dark);
  for (int r = 0; r < coded.mb_rows(); r++)
    for (int c = 0; c < coded.mb_cols(); c++) {
      const Macroblock& mb = coded.mbs[size_t(r * coded.mb_cols() + c)];
      int cx = c * 16 + 8, cy = r * 16 + 8;
      if (mb.mv.dx || mb.mv.dy) line(rgb, fr.width, fr.height, cx, cy, cx + 2 * mb.mv.dx, cy + 2 * mb.mv.dy, {255, 40, 40});
      dot(rgb, fr.width, fr.height, cx, cy, {60, 255, 60});
    }
  return rgb;
}

std::string db(double v) {
  char b[16];
  if (v > 999) return "  exact";
  std::snprintf(b, sizeof b, "%5.1f dB", v);
  return b;
}

int usage() {
  std::printf("usage: motion_lab [--frames N] [--gop N] [--qp N] [--range N] [--input f.yuv --size WxH]\n"
              "                  [--drop FRAME COL ROW] [--drift] [--show FRAME] out_prefix\n");
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  int w = 640, h = 360, frames = 30, gop = 10, qp = 28, range = 16, show = 1;
  int drop_frame = -1, drop_col = 0, drop_row = 0;
  bool drift = false;
  std::string input, prefix;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&] { return i + 1 < argc ? std::atoi(argv[++i]) : -1; };
    if (a == "--frames") frames = next();
    else if (a == "--gop") gop = next();
    else if (a == "--qp") qp = next();
    else if (a == "--range") range = next();
    else if (a == "--show") show = next();
    else if (a == "--drift") drift = true;
    else if (a == "--input" && i + 1 < argc) input = argv[++i];
    else if (a == "--size" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%dx%d", &w, &h) != 2) return usage();
    } else if (a == "--drop" && i + 3 < argc) {
      drop_frame = next(), drop_col = next(), drop_row = next();
    } else if (!a.empty() && a[0] != '-') prefix = a;
    else return usage();
  }
  if (prefix.empty() || frames < 1 || gop < 1 || qp < 0 || qp > kMaxQp || range < 0 || w < 16 || h < 16) return usage();

  // The source frames.
  std::vector<Frame> src;
  if (input.empty()) {
    for (int n = 0; n < frames; n++) src.push_back(test_pattern(w, h, n));
  } else {
    FILE* f = std::fopen(input.c_str(), "rb");
    size_t n = Frame::size_420(w, h);
    Bytes buf(n);
    while (f && int(src.size()) < frames && std::fread(buf.data(), 1, n, f) == n) {
      Frame fr;
      from_i420_bytes(buf.data(), n, w, h, fr);
      src.push_back(fr);
    }
    if (f) std::fclose(f);
    if (src.empty()) {
      std::printf("cannot read %s at %dx%d\n", input.c_str(), w, h);
      return 1;
    }
    frames = int(src.size());
  }
  const int cols = (w + 15) / 16, rows = (h + 15) / 16;
  if (drop_frame >= frames || drop_col >= cols || drop_row >= rows) {
    std::printf("--drop: frame < %d, col < %d, row < %d\n", frames, cols, rows);
    return 1;
  }

  std::printf("%dx%d, %d frames, GOP %d (I-frame every %d), QP %d, search range +-%d (%d candidates per macroblock)\n",
              w, h, frames, gop, gop, qp, range, (2 * range + 1) * (2 * range + 1));
  std::printf("%d x %d = %d macroblocks of 16x16; raw %zu bytes (%.0f kbit) per frame\n\n", cols, rows, cols * rows,
              Frame::size_420(w, h), double(Frame::size_420(w, h)) * 8 / 1000);

  FILE* rebuilt_file = std::fopen((prefix + "_rebuilt.yuv").c_str(), "wb");
  FILE* damaged_file = drop_frame >= 0 ? std::fopen((prefix + "_damaged.yuv").c_str(), "wb") : nullptr;
  FILE* damage_file = drop_frame >= 0 ? std::fopen((prefix + "_damage.yuv").c_str(), "wb") : nullptr;
  FILE* drift_file = drift ? std::fopen((prefix + "_drift.yuv").c_str(), "wb") : nullptr;

  std::printf("frame type    kbit   header     mv  residual  skipped   PSNR Y%s%s\n",
              drop_frame >= 0 ? "   after loss" : "", drift ? "   drifting enc." : "");
  Frame enc_ref, dec_damaged, drift_enc_ref, drift_dec;
  int64_t bits_i = 0, bits_p = 0;
  int count_i = 0, count_p = 0;
  for (int n = 0; n < frames; n++) {
    const bool intra = n % gop == 0;
    // The real encoder: predicts from its own decoded frame.
    EncodeResult r = encode_frame(src[size_t(n)], intra ? nullptr : &enc_ref, qp, range);
    const FrameStats& s = r.stats;
    (intra ? bits_i : bits_p) += s.total_bits();
    (intra ? count_i : count_p)++;
    std::printf("%5d   %s  %7.1f  %7lld %6lld  %8lld   %5.1f %%  %s", n, frame_type_name(r.coded.type),
                double(s.total_bits()) / 1000, (long long)s.header_bits, (long long)s.mv_bits,
                (long long)s.residual_bits, 100.0 * s.skipped / s.macroblocks, db(r.psnr_y).c_str());

    // A second decoder that lost one macroblock: it gets the same stream,
    // except that it conceals the lost block, and from then on it predicts
    // from its own (damaged) frames: as a real receiver does.
    if (drop_frame >= 0) {
      EncodedFrame got = r.coded;
      if (n == drop_frame) conceal_macroblock(got, drop_row * cols + drop_col);
      dec_damaged = decode_frame(got, intra ? nullptr : &dec_damaged);
      std::printf("   %s", db(psnr(src[size_t(n)].y, dec_damaged.y)).c_str());
      append_yuv(damaged_file, dec_damaged);
      append_yuv(damage_file, difference(dec_damaged, r.rebuilt, 8));
    }
    // A WRONG encoder: predicts from the original previous frame. Its decoder
    // (which only has decoded frames) drifts away from what it meant.
    if (drift) {
      EncodeResult d = encode_frame(src[size_t(n)], intra ? nullptr : &drift_enc_ref, qp, range);
      drift_dec = decode_frame(d.coded, intra ? nullptr : &drift_dec);
      drift_enc_ref = src[size_t(n)];
      std::printf("   %s", db(psnr(src[size_t(n)].y, drift_dec.y)).c_str());
      append_yuv(drift_file, drift_dec);
    }
    std::printf("\n");

    if (n == show && !intra) {
      write_ppm(prefix + "_vectors.ppm", draw_vectors(src[size_t(n)], r.coded), w, h);
      write_ppm(prefix + "_prediction.ppm", i420_to_rgb(r.prediction), w, h);
      write_ppm(prefix + "_residual.ppm", i420_to_rgb(difference(src[size_t(n)], r.prediction, 4)), w, h);
    }
    append_yuv(rebuilt_file, r.rebuilt);
    enc_ref = r.rebuilt;
  }
  for (FILE* f : {rebuilt_file, damaged_file, damage_file, drift_file})
    if (f) std::fclose(f);

  const double raw = double(Frame::size_420(w, h)) * 8;
  const double avg_i = count_i ? double(bits_i) / count_i : 0, avg_p = count_p ? double(bits_p) / count_p : 0;
  const double total = double(bits_i + bits_p);
  std::printf("\naverage I-frame %.1f kbit, P-frame %.1f kbit", avg_i / 1000, avg_p / 1000);
  if (count_p) std::printf(" (a P-frame costs %.1f %% of an I-frame)", 100.0 * avg_p / avg_i);
  std::printf("\nwhole sequence %.1f kbit = %.0f kbit/s at 30 frames/s; raw %.0f:1, all-I would be %.1f:1\n",
              total / 1000, total / frames * 30 / 1000, raw * frames / total, raw / avg_i);
  if (show >= frames || show % gop == 0) std::printf("(--show %d is not a P-frame: no vector pictures written)\n", show);
  std::printf("\nplay: ffplay -f rawvideo -pixel_format yuv420p -video_size %dx%d -framerate 30 %s_rebuilt.yuv\n", w, h,
              prefix.c_str());
  return 0;
}
