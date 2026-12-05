// encoder_lab — Step 29: which encoder settings suit real-time video? Measured,
// not guessed.
//
// One 10-second 1080p30 clip is encoded by x264 (through ffmpeg) many times,
// changing one setting at a time. Every result is read back with Step 27's
// analyzer and added up by h264/stats.h (bitrate, keyframe spikes, reordering,
// RTP packets per frame); ffmpeg's PSNR filter scores the quality against the
// original.
//
//   ./build/encoder_lab                     all experiments (about half a minute)
//   ./build/encoder_lab --only BF           just groups B and F
//   ./build/encoder_lab --size 1280x720     another picture size
//   ./build/encoder_lab --out DIR           where the .h264 and .csv files go
//                                           (default build/encoder_lab_out; not build/encoder_lab,
//                                           which is this program)
//
// Per run it writes NAME.h264 (open it with h264_info or ffplay) and NAME.csv
// (one line per frame: bytes, type, packets) for charts; summary.csv has one
// line per run.
//
// The clip is made from ffmpeg's built-in sources, so it is the same on every
// machine: a still, textured scene (a fractal) with sensor noise, and from 4 s
// to 7 s a moving picture crossing it, like someone walking past a camera on
// a wall. x264 here stands in for the P4's hardware encoder, which offers
// fewer knobs (Baseline only; bitrate, QP range, GOP, fps); the lab shows what
// those knobs do.
//
// Desktop only (it runs ffmpeg). Needs ffmpeg with libx264 on the PATH.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "h264/access_unit.h"
#include "h264/stats.h"

using namespace wr;
using namespace wr::h264;

namespace {

struct Run {
  char group;
  const char* name;  // file name too
  const char* what;  // one line for the table
  std::string args;  // x264 settings for ffmpeg
};

// Settings every run shares. -sc_threshold 0: no extra keyframes at scene
// changes, so each GOP is exactly what -g says (the moving picture would
// otherwise trigger one at 4 s in some runs and hide the effect being measured).
const char* kCommon = "-c:v libx264 -preset veryfast -sc_threshold 0";
const char* kBase = "-profile:v baseline";
const char* kCbr = "-b:v 4M -maxrate 4M -bufsize 4M";  // 4 Mbit/s, 1-second buffer

std::vector<Run> experiments() {
  auto s = [](std::initializer_list<const char*> parts) {
    std::string r;
    for (const char* p : parts) r += std::string(r.empty() ? "" : " ") + p;
    return r;
  };
  return {
      // A — rate control: who decides the bitrate?
      {'A', "A1_cqp28", "CQP 28: same QP for every frame", s({kBase, "-g 120 -qp 28"})},
      {'A', "A2_crf23", "CRF 23: constant quality (VBR)", s({kBase, "-g 120 -crf 23"})},
      {'A', "A3_abr4M", "ABR 4M: right average, no limit", s({kBase, "-g 120 -b:v 4M"})},
      {'A', "A4_cbr4M", "CBR 4M: 1 s buffer (VBV)", s({kBase, "-g 120", kCbr})},
      // B — keyframe interval at the same 4 Mbit/s
      {'B', "B1_gop1", "every frame an IDR", s({kBase, "-g 1", kCbr})},
      {'B', "B2_gop30", "IDR every 1 s", s({kBase, "-g 30", kCbr})},
      {'B', "B3_gop60", "IDR every 2 s", s({kBase, "-g 60", kCbr})},
      {'B', "B4_gop120", "IDR every 4 s (Matter's suggestion)", s({kBase, "-g 120", kCbr})},
      {'B', "B5_gop300", "one IDR, at the start", s({kBase, "-g 300", kCbr})},
      {'B', "B6_irefresh", "intra refresh, 4 s: no IDR after the first", s({kBase, "-g 120", kCbr, "-x264-params intra-refresh=1"})},
      // C — profiles at the same quality, no B-frames
      {'C', "C1_baseline", "Baseline: CAVLC", s({kBase, "-g 120 -crf 23"})},
      {'C', "C2_main", "Main: + CABAC", s({"-profile:v main -bf 0 -g 120 -crf 23"})},
      {'C', "C3_high", "High: + 8x8 transform", s({"-profile:v high -bf 0 -g 120 -crf 23"})},
      // D — B-frames
      {'D', "D1_bf0", "Main, no B-frames", s({"-profile:v main -bf 0 -g 120 -crf 23"})},
      {'D', "D2_bf2", "Main, 2 B-frames", s({"-profile:v main -bf 2 -g 120 -crf 23"})},
      {'D', "D3_bf3", "Main, 3 B-frames (pyramid)", s({"-profile:v main -bf 3 -g 120 -crf 23"})},
      // E — slices
      {'E', "E1_slice1", "one slice per frame", s({kBase, "-g 120", kCbr})},
      {'E', "E2_slices4", "4 slices per frame", s({kBase, "-g 120 -slices 4", kCbr})},
      {'E', "E3_slicemax", "slices of at most 1178 bytes (one per packet)", s({kBase, "-g 120", kCbr, "-x264-params slice-max-size=1178"})},
      // F — how big may a keyframe be? (the buffer size caps it)
      {'F', "F1_buf1s", "buffer 1 s (4 Mbit)", s({kBase, "-g 120", kCbr})},
      {'F', "F2_buf250ms", "buffer 250 ms", s({kBase, "-g 120 -b:v 4M -maxrate 4M -bufsize 1M"})},
      {'F', "F3_buf67ms", "buffer 2 frames", s({kBase, "-g 120 -b:v 4M -maxrate 4M -bufsize 266k"})},
      {'F', "F4_buf33ms", "buffer 1 frame", s({kBase, "-g 120 -b:v 4M -maxrate 4M -bufsize 133k"})},
  };
}

const char* group_title(char g) {
  switch (g) {
    case 'A': return "A. Rate control: who decides the bitrate?";
    case 'B': return "B. Keyframe interval, all at CBR 4 Mbit/s";
    case 'C': return "C. Profiles at the same quality (CRF 23)";
    case 'D': return "D. B-frames (Main, CRF 23)";
    case 'E': return "E. Slices (CBR 4 Mbit/s)";
    default: return "F. Keyframe size against the rate-control buffer (CBR 4 Mbit/s)";
  }
}

// The clip, as an ffmpeg filter graph (lavfi). Built-in sources only, so it
// is the same everywhere; generated again for each PSNR comparison.
std::string source_graph(int w, int h) {
  char g[1024];
  std::snprintf(g, sizeof g,
                // background: one frame of a fractal, repeated for 300 frames
                "mandelbrot=s=%dx%d:r=30:start_scale=0.3:end_scale=0.3,trim=end_frame=1,"
                "loop=loop=299:size=1,setpts=N/30/TB[bg];"
                // foreground: a quarter-size moving test picture
                "testsrc2=s=%dx%d:r=30,trim=end_frame=300[fg];"
                // crossing the scene from 4 s to 7 s
                "[bg][fg]overlay=x='(t-4)/3*(W-w)':y=%d:enable='between(t,4,7)',"
                // sensor noise, different in every frame (as in a real camera)
                "noise=alls=6:allf=t,format=yuv420p[out0]",
                w, h, w / 4 / 2 * 2, h / 4 / 2 * 2, h * 500 / 1080);
  return g;
}

bool read_file(const std::string& path, Bytes& out) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  uint8_t buf[65536];
  for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) out.insert(out.end(), buf, buf + n);
  std::fclose(f);
  return true;
}

// Runs a command, returns its output (stdout and stderr) and exit status.
int run(const std::string& cmd, std::string* output = nullptr) {
  FILE* p = popen((cmd + " 2>&1").c_str(), "r");
  if (!p) return -1;
  char buf[4096];
  std::string out;
  for (size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) out.append(buf, n);
  int status = pclose(p);
  if (output) *output = out;
  return status;
}

// ffmpeg's psnr filter prints "... average:35.85 min:25.07 max:38.10".
bool parse_psnr(const std::string& out, double* avg, double* min) {
  const char* a = std::strstr(out.c_str(), "average:");
  const char* m = std::strstr(out.c_str(), " min:");
  if (!a || !m) return false;
  *avg = std::strtod(a + 8, nullptr);
  *min = std::strtod(m + 5, nullptr);
  return true;
}

void print_header() {
  std::printf("  %-12s %6s %6s %5s %7s %6s %5s %7s %5s %4s %5s %4s %3s %5s %5s  %s\n", "run", "kbit/s", "peak", "IDRs",
              "IDR B", "P/B B", "IDR/P", "largest", "pkt/f", "max", "FU-A", "hold", "slc", "PSNR", "min", "settings");
}

}  // namespace

int main(int argc, char** argv) {
  int w = 1920, h = 1080;
  std::string out_dir = "build/encoder_lab_out", only;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--size" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%dx%d", &w, &h) != 2 || w < 64 || h < 64 || w % 2 || h % 2)
        return std::printf("bad --size (WxH, even, at least 64x64)\n"), 1;
    } else if (a == "--out" && i + 1 < argc) {
      out_dir = argv[++i];
    } else if (a == "--only" && i + 1 < argc) {
      only = argv[++i];
    } else {
      std::printf("usage: encoder_lab [--size WxH] [--only ABCDEF] [--out DIR]\n");
      return 1;
    }
  }
  if (run("ffmpeg -hide_banner -encoders | grep -q libx264") != 0) {
    std::printf("needs ffmpeg with libx264 on the PATH (e.g. brew install ffmpeg)\n");
    return 1;
  }
  if (run("mkdir -p '" + out_dir + "'") != 0) return std::printf("cannot create %s\n", out_dir.c_str()), 1;

  const std::string src = source_graph(w, h);
  std::printf("encoder_lab: %dx%d, 30 frames/s, 10 s (still scene; something moves from 4 s to 7 s)\n", w, h);
  std::printf("RTP payload limit %zu bytes (1200-byte packets). Files in %s/\n\n", kDefaultRtpPayload,
              out_dir.c_str());
  std::printf("  kbit/s  average bitrate        peak   busiest 1-second window\n"
              "  IDRs    keyframes in 10 s      IDR B  average keyframe bytes   P/B B  average other frame\n"
              "  IDR/P   keyframe / other       largest  biggest frame (bytes)\n"
              "  pkt/f   RTP packets per frame  max    packets of the biggest frame   FU-A  share of fragments\n"
              "  hold    frames the decoder holds back (B-frames)   slc  slices per frame (most)\n"
              "  PSNR    quality in dB (average, worst frame); +6 dB = half the error\n");

  FILE* summary = std::fopen((out_dir + "/summary.csv").c_str(), "w");
  if (summary)
    std::fprintf(summary,
                 "run,settings,kbps,peak_kbps,keyframes,avg_keyframe,avg_other,largest,avg_packets,max_packets,"
                 "fu_a_share,reorder,max_slices,psnr,psnr_min\n");

  char group = 0;
  int failed = 0;
  for (const Run& r : experiments()) {
    if (!only.empty() && only.find(r.group) == std::string::npos) continue;
    if (r.group != group) {
      group = r.group;
      std::printf("\n%s\n", group_title(group));
      print_header();
    }
    const std::string file = out_dir + "/" + r.name + ".h264";
    std::string log;
    if (run("ffmpeg -v error -y -f lavfi -i \"" + src + "\" " + kCommon + " " + r.args + " '" + file + "'", &log) !=
        0) {
      std::printf("  %-12s encode failed: %s\n", r.name, log.c_str());
      failed++;
      continue;
    }
    double psnr = 0, psnr_min = 0;
    run("ffmpeg -v info -i '" + file + "' -f lavfi -i \"" + src + "\" -lavfi \"[0:v][1:v]psnr\" -f null -", &log);
    parse_psnr(log, &psnr, &psnr_min);

    Bytes data;
    read_file(file, data);
    Stream s = analyze(data.data(), data.size());
    StreamStats st = stream_stats(s, kDefaultRtpPayload, 30);
    int packets = 0, fu_a = 0;
    for (const FrameStats& f : st.frames) {
      packets += f.packets.total();
      fu_a += f.packets.fu_a;
    }
    double fu_share = packets ? 100.0 * fu_a / packets : 0;

    std::printf("  %-12s %6.0f %6.0f %5d %7.0f %6.0f %5.1f %7zu %5.1f %4d %4.0f%% %4d %3d %5.1f %5.1f  %s\n", r.name,
                st.avg_kbps, st.peak_kbps, st.keyframes, st.avg_keyframe, st.avg_other, st.keyframe_ratio(),
                st.largest_frame, st.avg_packets, st.max_packets, fu_share, st.reorder_frames, st.max_slices, psnr,
                psnr_min, r.what);
    for (const std::string& e : s.errors) std::printf("               analyzer: %s\n", e.c_str());
    if (summary)
      std::fprintf(summary, "%s,\"%s\",%.0f,%.0f,%d,%.0f,%.0f,%zu,%.2f,%d,%.1f,%d,%d,%.2f,%.2f\n", r.name,
                   r.args.c_str(), st.avg_kbps, st.peak_kbps, st.keyframes, st.avg_keyframe, st.avg_other,
                   st.largest_frame, st.avg_packets, st.max_packets, fu_share, st.reorder_frames, st.max_slices, psnr,
                   psnr_min);

    if (FILE* csv = std::fopen((out_dir + "/" + r.name + ".csv").c_str(), "w")) {
      std::fprintf(csv, "frame,bytes,type,packets,fu_a\n");
      for (size_t i = 0; i < st.frames.size(); i++) {
        const FrameStats& f = st.frames[i];
        std::fprintf(csv, "%zu,%zu,%s,%d,%d\n", i, f.bytes, f.idr ? "IDR" : slice_type_name(f.type), f.packets.total(),
                     f.packets.fu_a);
      }
      std::fclose(csv);
    }
  }
  if (summary) std::fclose(summary);
  return failed ? 2 : 0;
}
