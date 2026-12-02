// mp4_split — Step C1.4: cut a fragmented MP4 into the pieces a player fetches.
//
//   ./build-pushav/mp4_split <file.mp4> <out_dir>
//
// writes
//   init.mp4        everything before the first moof (ftyp + moov): the INIT SEGMENT
//   seg_<n>.m4s     one moof + mdat each (n = the mfhd sequence number): MEDIA SEGMENTS
//   pieces.json     codec string, and per segment its time, duration and first frame
//
// Nothing is rewritten: every piece is a byte range of the original file. That
// is the point — a fragmented MP4 is ALREADY a row of independent pieces; HLS
// and DASH only add a list of their URLs (C1.6, C1.7), and Push AV uploads them
// one by one (track.init, segment_1001.m4s, ...).
//
// The mfra box at the end (an index of the whole file) is left out: a player
// that receives pieces one by one never sees a "whole file".
//
// pieces.json is a tiny made-up manifest for web/mse.html, not a standard.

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

static bool write_file(const std::string& path, const uint8_t* data, size_t size) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(data, 1, size, f) == size;
  return std::fclose(f) == 0 && ok;
}

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: mp4_split <fragmented.mp4> <out_dir>   (the folder must exist)\n");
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
    std::fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
    return 1;
  }
  const mp4::Track* video = nullptr;
  for (const mp4::Track& t : *tracks)
    if (t.avc && !t.fragments.empty()) video = &t;
  if (!video) {
    std::fprintf(stderr, "no fragmented H.264 track: nothing to split (a classic MP4 has no pieces)\n");
    return 1;
  }

  // The top-level boxes: where each piece begins and ends.
  struct Top {
    uint32_t type;
    uint64_t offset, end;
  };
  std::vector<Top> top;
  mp4::walk(
      file.data(), file.size(),
      [&](const mp4::Box& b) {
        if (b.depth == 0) top.push_back({b.type, b.offset, b.offset + b.size});
      },
      &error);

  // init = up to the first moof. A segment = a moof and everything after it up
  // to the next moof (its mdat; in other files also styp, sidx, prft), minus mfra.
  std::vector<std::pair<uint64_t, uint64_t>> segments;
  uint64_t init_end = 0;
  for (const Top& b : top) {
    if (b.type == mp4::fourcc("mfra")) continue;
    if (b.type == mp4::fourcc("moof")) segments.push_back({b.offset, b.end});
    else if (segments.empty()) init_end = b.end;
    else segments.back().second = b.end;
  }

  const std::string dir = argv[2];
  const mp4::Track& t = *video;
  const std::string codec = mp4::codec_string(*t.avc);
  if (!write_file(dir + "/init.mp4", file.data(), size_t(init_end))) {
    std::fprintf(stderr, "cannot write %s/init.mp4\n", dir.c_str());
    return 1;
  }
  std::printf("init.mp4      %6" PRIu64 " bytes  ftyp + moov: codec %s, %ux%u, timescale %" PRIu32 "\n", init_end,
              codec.c_str(), t.width, t.height, t.timescale);

  std::string json = "{\n  \"mime\": \"video/mp4; codecs=\\\"" + codec + "\\\"\",\n  \"init\": \"init.mp4\",\n  \"segments\": [\n";
  for (size_t i = 0; i < segments.size(); i++) {
    // The video track's fragment that lives in this moof: its time and first frame.
    const mp4::Fragment* f = nullptr;
    for (const mp4::Fragment& x : t.fragments)
      if (x.moof_offset == segments[i].first) f = &x;
    if (!f) {
      std::fprintf(stderr, "moof at %" PRIu64 " has no frames of the video track\n", segments[i].first);
      return 1;
    }
    uint64_t duration = 0;
    for (size_t k = f->first_sample; k < f->first_sample + f->sample_count; k++) duration += t.samples[k].duration;
    bool key = f->sample_count > 0 && t.samples[f->first_sample].keyframe;
    double start = double(f->decode_time) / t.timescale, length = double(duration) / t.timescale;

    std::string name = "seg_" + std::to_string(f->sequence) + ".m4s";
    uint64_t size = segments[i].second - segments[i].first;
    if (!write_file(dir + "/" + name, file.data() + segments[i].first, size_t(size))) {
      std::fprintf(stderr, "cannot write %s/%s\n", dir.c_str(), name.c_str());
      return 1;
    }
    std::printf("%-13s %6" PRIu64 " bytes  %3zu frames  %7.3f s + %.3f s  %s\n", name.c_str(), size, f->sample_count,
                start, length, key ? "starts with a keyframe" : "starts with a P frame");
    char row[200];
    std::snprintf(row, sizeof row, "    {\"file\": \"%s\", \"start\": %.6f, \"duration\": %.6f, \"keyframe\": %s}%s\n",
                  name.c_str(), start, length, key ? "true" : "false", i + 1 < segments.size() ? "," : "");
    json += row;
  }
  json += "  ]\n}\n";
  if (!write_file(dir + "/pieces.json", reinterpret_cast<const uint8_t*>(json.data()), json.size())) {
    std::fprintf(stderr, "cannot write %s/pieces.json\n", dir.c_str());
    return 1;
  }
  std::printf("pieces.json   the list web/mse.html reads (mime type with codec string, segment times)\n");
  return 0;
}
