// h264_encode — Step 28: our own H.264 encoder (I_PCM + skipped macroblocks).
//
//   ./build/h264_encode out.h264                         90 frames of the test pattern, 320x180, 30 fps
//   ./build/h264_encode --size 640x360 --frames 60 --keyint 30 out.h264
//   ./build/h264_encode --no-skip out.h264               every frame fully I_PCM
//   ./build/h264_encode --input clip.yuv --size 640x360 out.h264
//   ./build/h264_encode --yuv-out src.yuv out.h264       also write the exact input frames
//
// Check it with three independent tools:
//   ./build/h264_info out.h264                           our parser (Step 27)
//   ffprobe -show_frames out.h264                        ffmpeg's parser
//   ffmpeg -i out.h264 -f rawvideo -pix_fmt yuv420p dec.yuv && cmp dec.yuv src.yuv
//                                                        ffmpeg's DECODER: I_PCM is lossless,
//                                                        so the bytes must be identical
//   ffplay out.h264

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "h264/pcm_encoder.h"
#include "video/layout.h"
#include "video/pattern.h"

using namespace wr;

int main(int argc, char** argv) {
  h264::EncoderConfig cfg;
  cfg.width = 320, cfg.height = 180;
  int frames = 90;
  std::string input, out_path, yuv_out;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto num = [&] { return i + 1 < argc ? std::atoi(argv[++i]) : 0; };
    if (a == "--size" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%dx%d", &cfg.width, &cfg.height) != 2) return std::printf("bad --size\n"), 1;
    } else if (a == "--frames") frames = num();
    else if (a == "--fps") cfg.fps_num = num();
    else if (a == "--keyint") cfg.keyframe_interval = num();
    else if (a == "--no-skip") cfg.skip_unchanged = false;
    else if (a == "--input" && i + 1 < argc) input = argv[++i];
    else if (a == "--yuv-out" && i + 1 < argc) yuv_out = argv[++i];
    else if (!a.empty() && a[0] != '-') out_path = a;
    else return std::printf("unknown option %s\n", a.c_str()), 1;
  }
  if (out_path.empty() || frames < 1) {
    std::printf("usage: h264_encode [--size WxH] [--frames N] [--fps N] [--keyint N] [--no-skip]\n"
                "                   [--input f.yuv] [--yuv-out src.yuv] out.h264\n");
    return 1;
  }
  h264::PcmEncoder enc(cfg);
  if (!enc.ok()) return std::printf("%s\n", enc.error().c_str()), 1;

  FILE* in = input.empty() ? nullptr : std::fopen(input.c_str(), "rb");
  if (!input.empty() && !in) return std::printf("cannot open %s\n", input.c_str()), 1;
  FILE* out = std::fopen(out_path.c_str(), "wb");
  FILE* src_out = yuv_out.empty() ? nullptr : std::fopen(yuv_out.c_str(), "wb");
  if (!out) return std::printf("cannot write %s\n", out_path.c_str()), 1;

  const h264::Sps& sps = enc.sps();
  const double fps = double(cfg.fps_num) / cfg.fps_den;
  std::printf("%dx%d at %.0f frames/s, keyframe every %d, %s\n", cfg.width, cfg.height, fps, cfg.keyframe_interval,
              cfg.skip_unchanged ? "unchanged macroblocks skipped" : "every macroblock I_PCM");
  std::printf("SPS: %s, level %s (profile-level-id %s), %dx%d macroblocks, crop right %d bottom %d units\n",
              sps.profile_name().c_str(), sps.level_name().c_str(), sps.profile_level_id().c_str(), sps.width_in_mbs,
              sps.height_in_map_units, sps.crop_right, sps.crop_bottom);
  if (h264::level_for(cfg.width, cfg.height, fps) == 0)
    std::printf("note: raw video at this size and rate exceeds even level 5.2's bitrate; the SPS claims 5.2\n");
  std::printf("\n  frame  type    bytes   coded  skipped\n");

  size_t total = 0, raw = video::Frame::size_420(cfg.width, cfg.height);
  int n = 0;
  for (; n < frames; n++) {
    video::Frame f;
    if (in) {
      Bytes buf(raw);
      if (std::fread(buf.data(), 1, raw, in) != raw) break;
      video::from_i420_bytes(buf.data(), raw, cfg.width, cfg.height, f);
    } else {
      f = video::test_pattern(cfg.width, cfg.height, n);
    }
    if (src_out) {
      Bytes b = video::to_i420_bytes(f);
      std::fwrite(b.data(), 1, b.size(), src_out);
    }
    h264::Picture pic{f.width, f.height, f.y.data(), f.u.data(), f.v.data(), f.width, f.cw()};
    Bytes au = enc.encode(pic);
    std::fwrite(au.data(), 1, au.size(), out);
    total += au.size();
    const h264::FrameInfo& info = enc.last();
    if (n < 12 || info.idr || n == frames - 1)
      std::printf("  %5d  %-4s %8zu  %6d  %7d\n", n, info.idr ? "IDR" : "P", info.bytes, info.coded, info.skipped);
    else if (n == 12)
      std::printf("    ...\n");
  }
  std::fclose(out);
  if (in) std::fclose(in);
  if (src_out) std::fclose(src_out);
  if (n == 0) return std::printf("no frames\n"), 1;

  std::printf("\n%d frames, %zu bytes = %.0f kbit/s at %.0f frames/s; raw would be %.0f kbit/s (%.1f:1)\n", n, total,
              double(total) * 8 / (n / fps) / 1000, fps, double(raw) * 8 * fps / 1000, double(raw) * n / double(total));
  std::printf("check: ./build/h264_info %s ; ffplay %s\n", out_path.c_str(), out_path.c_str());
  return 0;
}
