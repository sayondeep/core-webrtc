// mp4_init — Step C1.8: write OUR init segment for an existing recording.
//
//   ./build-pushav/mp4_init <recording.mp4> <our_init.mp4> [combined.mp4]
//
// Takes the codec setup of the recording's H.264 track (SPS, PPS, picture
// size, timescale, track id), writes a CMAF header with our own writer, and —
// with a third argument — a file made of OUR header followed by the
// recording's own fragments (moof + mdat, untouched).
//
// The combined file is the test: the frames were encoded for the original
// header, so they only decode if ours says the same thing.
//
//   ./build-pushav/mp4_dump our_init.mp4          the tree we wrote
//   ./build-pushav/cmaf_check combined.mp4        the rules
//   ./build-pushav/mp4_split combined.mp4 dir     ... and play it: web/mse.html

#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

#include "mp4/box.h"
#include "mp4/init_segment.h"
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

static bool write_file(const char* path, const Bytes& data) {
  std::FILE* f = std::fopen(path, "wb");
  if (!f) return false;
  bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
  return std::fclose(f) == 0 && ok;
}

int main(int argc, char** argv) {
  if (argc != 3 && argc != 4) {
    std::fprintf(stderr, "usage: mp4_init <recording.mp4> <our_init.mp4> [combined.mp4]\n");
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
    if (t.avc && !video) video = &t;
  if (!video) {
    std::fprintf(stderr, "no H.264 track in %s\n", argv[1]);
    return 1;
  }

  mp4::VideoTrackConfig config;
  config.track_id = video->id;
  config.timescale = video->timescale;
  config.width = video->width;
  config.height = video->height;
  config.sps = video->avc->sps[0];
  config.pps = video->avc->pps[0];
  Bytes init;
  if (!mp4::write_init_segment(config, init, &error)) {
    std::fprintf(stderr, "cannot write the init segment: %s\n", error.c_str());
    return 1;
  }
  if (!write_file(argv[2], init)) {
    std::fprintf(stderr, "cannot write %s\n", argv[2]);
    return 1;
  }
  std::printf("%s: %zu bytes — track %" PRIu32 ", %ux%u, %s, timescale %" PRIu32 ", SPS %zu + PPS %zu bytes\n", argv[2],
              init.size(), config.track_id, config.width, config.height, mp4::codec_string(*video->avc).c_str(),
              config.timescale, config.sps.size(), config.pps.size());

  if (argc == 4) {
    // Our header, then the recording from its first moof on (without the mfra index at the end).
    uint64_t first_moof = 0, end = file.size();
    bool found = false;
    mp4::walk(
        file.data(), file.size(),
        [&](const mp4::Box& b) {
          if (b.depth != 0) return;
          if (b.type == mp4::fourcc("moof") && !found) first_moof = b.offset, found = true;
          if (b.type == mp4::fourcc("mfra")) end = b.offset;
        },
        &error);
    if (!found) {
      std::fprintf(stderr, "%s has no fragments (a classic MP4): nothing to put behind the header\n", argv[1]);
      return 1;
    }
    Bytes combined = init;
    combined.insert(combined.end(), file.begin() + long(first_moof), file.begin() + long(end));
    if (!write_file(argv[3], combined)) {
      std::fprintf(stderr, "cannot write %s\n", argv[3]);
      return 1;
    }
    std::printf("%s: %zu bytes — our header (%zu) + the recording's fragments (%" PRIu64 "; its own header was %" PRIu64 ")\n",
                argv[3], combined.size(), init.size(), end - first_moof, first_moof);
  }
  return 0;
}
