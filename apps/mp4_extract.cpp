// mp4_extract — Steps C1.2–C1.3: read an MP4's index — classic sample tables
// or fragments — print one row per frame, and write the video as a raw H.264
// file (Annex B).
//
//   ./build/mp4_extract tests/data/classic_small.mp4                 table only
//   ./build/mp4_extract tests/data/classic_small.mp4 out.h264        and the .h264
//
// Read the table next to the boxes mp4_dump printed. In a classic file every
// number comes from stsz, stco, stsc, stts, ctts or stss; in a fragmented file
// from each moof's tfhd, tfdt and trun (and the defaults in moov/mvex/trex).

#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

#include "mp4/box.h"
#include "mp4/sample_table.h"

using namespace wr;

static bool read_file(const char* path, std::vector<uint8_t>& out) {
  std::FILE* f = std::fopen(path, "rb");
  if (!f) return false;
  uint8_t buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
  std::fclose(f);
  return true;
}

// "5 1 1" -> "IDR SEI ..." — the NAL types that matter here (Step 27 does the rest).
static std::string nal_names(const std::vector<uint8_t>& types) {
  std::string s;
  for (uint8_t t : types) {
    s += s.empty() ? "" : " ";
    s += t == 5 ? "IDR" : t == 1 ? "slice" : t == 6 ? "SEI" : t == 7 ? "SPS" : t == 8 ? "PPS" : t == 9 ? "AUD"
                                                                                                        : std::to_string(t);
  }
  return s;
}

int main(int argc, char** argv) {
  if (argc != 2 && argc != 3) {
    std::fprintf(stderr, "usage: mp4_extract <file.mp4> [out.h264]\n");
    return 2;
  }
  std::vector<uint8_t> file;
  if (!read_file(argv[1], file)) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  std::string error;
  auto tracks = mp4::read_tracks(file.data(), file.size(), &error);
  if (!tracks) {
    std::fprintf(stderr, "cannot read the sample tables: %s\n", error.c_str());
    return 1;
  }

  const mp4::Track* video = nullptr;
  for (const mp4::Track& t : *tracks) {
    std::printf("track %" PRIu32 "  %s  codec %s  timescale %" PRIu32 " ticks/s  duration %.3f s  %zu samples", t.id,
                mp4::fourcc_text(t.handler).c_str(), mp4::fourcc_text(t.codec).c_str(), t.timescale,
                double(t.duration) / double(t.timescale), t.samples.size());
    if (!t.fragments.empty()) std::printf(" in %zu fragment(s)", t.fragments.size());
    std::printf("\n");
    if (t.handler == mp4::fourcc("vide")) std::printf("          picture %ux%u\n", t.width, t.height);
    if (t.avc) {
      std::printf("          %s  profile %u  level %u.%u  %u-byte NAL lengths  SPS %zu byte(s)  PPS %zu byte(s)\n",
                  mp4::codec_string(*t.avc).c_str(), t.avc->profile, t.avc->level / 10, t.avc->level % 10,
                  t.avc->length_size, t.avc->sps[0].size(), t.avc->pps[0].size());
      if (!video && !t.samples.empty()) video = &t;
    }
  }
  if (!video) {
    std::printf("\nno H.264 track with samples\n");
    return 0;
  }

  // One row per frame. Times in ms, converted from the track's ticks.
  const mp4::Track& t = *video;
  auto ms = [&](int64_t ticks) { return double(ticks) * 1000.0 / double(t.timescale); };
  bool b_frames = false;
  const bool fragmented = !t.fragments.empty();
  std::printf("\n%5s %6s %9s %7s %10s %10s %9s  %s\n", "#", fragmented ? "frag" : "chunk", "offset", "size", "decode ms", "display ms", "", "NAL units");

  Bytes h264;
  uint64_t bytes = 0;
  size_t keyframes = 0;
  for (size_t i = 0; i < t.samples.size(); i++) {
    const mp4::Sample& s = t.samples[i];
    std::vector<uint8_t> types;
    // Before every keyframe: SPS + PPS, so a decoder could start at any of them.
    if (!mp4::append_annex_b(*t.avc, file.data() + s.offset, s.size, s.keyframe, h264, &types)) {
      std::fprintf(stderr, "sample %zu: NAL lengths do not fill the sample\n", i + 1);
      return 1;
    }
    if (s.display_offset != 0) b_frames = true;
    if (s.keyframe) keyframes++;
    bytes += s.size;
    std::printf("%5zu %6" PRIu32 " %9" PRIu64 " %7" PRIu32 " %10.1f %10.1f %9s  %s\n", i + 1, fragmented ? s.fragment : s.chunk, s.offset, s.size,
                ms(int64_t(s.decode_time)), ms(int64_t(s.decode_time) + s.display_offset),
                s.keyframe ? "KEYFRAME" : "", nal_names(types).c_str());
  }

  // From the first frame's time to the end of the last: a stream need not start at 0.
  double seconds = double(t.samples.back().decode_time + t.samples.back().duration - t.samples.front().decode_time) /
                   double(t.timescale);
  std::printf("\n%zu frames in %.3f s = %.2f fps · %zu keyframe(s) · %.0f kbit/s · %s\n", t.samples.size(), seconds,
              double(t.samples.size()) / seconds, keyframes, double(bytes) * 8 / seconds / 1000,
              b_frames ? "display order differs from decode order: B-frames" : "display order = decode order: no B-frames");

  // The timeline, one fragment per row: where it sits (tfdt), whether it
  // continues where the previous one ended, and whether a player could start
  // there (first frame a keyframe) — the questions every segment must answer.
  if (fragmented) {
    std::printf("\n%5s %9s %12s %9s %7s %8s  %s\n", "frag", "moof at", "start (tfdt)", "duration", "frames", "bytes",
                "starts with / continues");
    for (const mp4::Fragment& f : t.fragments) {
      uint64_t duration = 0, size = 0;
      for (size_t i = f.first_sample; i < f.first_sample + f.sample_count; i++) {
        duration += t.samples[i].duration;
        size += t.samples[i].size;
      }
      bool key = f.sample_count > 0 && t.samples[f.first_sample].keyframe;
      std::string joins = !f.has_tfdt                       ? "no tfdt: carried on"
                          : &f == &t.fragments[0]            ? "first"
                          : f.decode_time == f.expected_time ? "continues"
                          : "GAP of " + std::to_string(int64_t(f.decode_time - f.expected_time)) + " ticks";
      std::printf("%5" PRIu32 " %9" PRIu64 " %9.1f ms %6.1f ms %7zu %8" PRIu64 "  %s, %s\n", f.sequence, f.moof_offset,
                  ms(int64_t(f.decode_time)), ms(int64_t(duration)), f.sample_count, size,
                  key ? "keyframe" : "NOT a keyframe", joins.c_str());
    }
  }

  if (argc == 3) {
    std::FILE* out = std::fopen(argv[2], "wb");
    if (!out || std::fwrite(h264.data(), 1, h264.size(), out) != h264.size()) {
      std::fprintf(stderr, "cannot write %s\n", argv[2]);
      return 1;
    }
    std::fclose(out);
    std::printf("wrote %s: %zu bytes of Annex-B H.264 (start codes; SPS + PPS before each keyframe)\n", argv[2],
                h264.size());
  }
  return 0;
}
