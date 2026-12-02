// mp4_mux — Step C1.9: a raw H.264 file in, a fragmented MP4 out. Every box is ours.
//
//   ./build-pushav/mp4_mux <in.h264> <width> <height> <fps> <out.mp4>
//
//   ./build-pushav/mp4_extract tests/data/classic_small.mp4 clip.h264     (a .h264 to start from)
//   ./build-pushav/mp4_mux clip.h264 224 128 15 ours.mp4
//   ./build-pushav/cmaf_check ours.mp4
//   open ours.mp4
//
// What it does, and the recorder will do with live frames:
//   - cuts the stream into NAL units at the start codes, and into frames
//   - takes SPS and PPS out of the stream -> the init segment
//   - gives every NAL unit a 4-byte length instead of its start code
//   - starts a new fragment (moof + mdat) at every keyframe
//
// Two things a raw file does not have, so they are arguments: the picture
// size (inside the SPS; needs Track A's parser) and the frame times (a file
// has none: frame i is given the time i / fps).
//
// Frames are told apart by "a slice ends a frame", which is true for encoders
// that write one slice per frame (Chrome, Apple's, the P4's). The camera
// path does not need this: its encoder hands over one frame at a time.

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "mp4/avc.h"
#include "mp4/fragment_writer.h"
#include "mp4/init_segment.h"

using namespace wr;

int main(int argc, char** argv) {
  if (argc != 6) {
    std::fprintf(stderr, "usage: mp4_mux <in.h264> <width> <height> <fps> <out.mp4>\n");
    return 2;
  }
  const int width = std::atoi(argv[2]), height = std::atoi(argv[3]);
  const double fps = std::atof(argv[4]);
  if (width <= 0 || width > 65535 || height <= 0 || height > 65535 || fps <= 0 || fps > 1000) {
    std::fprintf(stderr, "width, height and fps must be positive numbers\n");
    return 2;
  }
  std::vector<uint8_t> in;
  if (std::FILE* f = std::fopen(argv[1], "rb")) {
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) in.insert(in.end(), buf, buf + n);
    std::fclose(f);
  } else {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }

  // Frames: runs of NAL units, each run ending with a slice (type 1 or 5).
  std::vector<mp4::Nal> nals = mp4::split_annex_b(in.data(), in.size());
  struct Span {
    const uint8_t* begin;
    const uint8_t* end;
  };
  std::vector<Span> frames;
  const uint8_t* begin = nullptr;
  for (const mp4::Nal& n : nals) {
    if (!begin) begin = n.data - 3;  // back over its start code
    if (n.type() == 1 || n.type() == 5) {
      frames.push_back({begin, n.data + n.size});
      begin = nullptr;
    }
  }
  if (frames.empty()) {
    std::fprintf(stderr, "%s: no H.264 picture found (is it Annex B, with start codes?)\n", argv[1]);
    return 1;
  }

  mp4::VideoTrackConfig config;  // track 1, 90000 ticks per second
  config.width = uint16_t(width);
  config.height = uint16_t(height);
  const auto time_of = [&](size_t i) { return uint64_t(double(i) * config.timescale / fps + 0.5); };

  Bytes out;
  std::string error;
  mp4::FragmentWriter fragment(config.track_id);
  uint32_t sequence = 0;
  size_t keyframes = 0, media = 0;
  bool have_init = false;
  for (size_t i = 0; i < frames.size(); i++) {
    Bytes sample;
    mp4::FrameNals found;
    mp4::annex_b_to_sample(frames[i].begin, size_t(frames[i].end - frames[i].begin), sample, &found);

    if (!have_init) {  // the first frame must bring SPS and PPS: they become the init segment
      if (found.sps.empty() || found.pps.empty() || !found.keyframe) {
        std::fprintf(stderr, "the stream must start with SPS, PPS and a keyframe\n");
        return 1;
      }
      config.sps = found.sps;
      config.pps = found.pps;
      if (!mp4::write_init_segment(config, out, &error)) {
        std::fprintf(stderr, "init segment: %s\n", error.c_str());
        return 1;
      }
      std::printf("init segment   %zu bytes: %dx%d, timescale %" PRIu32 ", SPS %zu + PPS %zu bytes taken out of the stream\n",
                  out.size(), width, height, config.timescale, config.sps.size(), config.pps.size());
      have_init = true;
    } else if ((!found.sps.empty() && found.sps != config.sps) || (!found.pps.empty() && found.pps != config.pps)) {
      std::fprintf(stderr, "frame %zu: the SPS or PPS changed — that needs a new init segment (not handled here)\n", i + 1);
      return 1;
    }

    // A keyframe closes the fragment before it; its time ends that fragment's last frame.
    if (found.keyframe && !fragment.empty()) {
      size_t before = out.size(), count = fragment.frames();
      uint64_t start = fragment.first_time();
      if (!fragment.finish(++sequence, time_of(i), out, &error)) {
        std::fprintf(stderr, "fragment %" PRIu32 ": %s\n", sequence, error.c_str());
        return 1;
      }
      std::printf("fragment %-4" PRIu32 "  %6zu bytes  %3zu frames  %8.3f s\n", sequence, out.size() - before, count,
                  double(start) / config.timescale);
    }
    if (!fragment.add(sample.data(), sample.size(), time_of(i), found.keyframe, &error)) {
      std::fprintf(stderr, "frame %zu: %s\n", i + 1, error.c_str());
      return 1;
    }
    keyframes += found.keyframe;
    media += sample.size();
  }
  // The last fragment: nothing follows, so the last frame lasts one frame period.
  size_t before = out.size(), count = fragment.frames();
  uint64_t start = fragment.first_time();
  if (!fragment.finish(++sequence, time_of(frames.size()), out, &error)) {
    std::fprintf(stderr, "fragment %" PRIu32 ": %s\n", sequence, error.c_str());
    return 1;
  }
  std::printf("fragment %-4" PRIu32 "  %6zu bytes  %3zu frames  %8.3f s\n", sequence, out.size() - before, count,
              double(start) / config.timescale);

  std::FILE* f = std::fopen(argv[5], "wb");
  if (!f || std::fwrite(out.data(), 1, out.size(), f) != out.size()) {
    std::fprintf(stderr, "cannot write %s\n", argv[5]);
    return 1;
  }
  std::fclose(f);
  std::printf("%s: %zu bytes — %zu frames, %zu keyframes, %" PRIu32 " fragments; media %zu bytes, boxes %zu (%.1f %%)\n", argv[5],
              out.size(), frames.size(), keyframes, sequence, media, out.size() - media,
              100.0 * double(out.size() - media) / double(out.size()));
  return 0;
}
