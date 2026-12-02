// hls_dump — Step C1.6: read an HLS playlist and say what a player learns from it.
//
//   curl -o master.m3u8 https://.../master.m3u8
//   ./build-pushav/hls_dump master.m3u8        the versions of the stream
//   ./build-pushav/hls_dump prog_index.m3u8    the segments of one version
//
// For a media playlist it prints what is NOT written in the file: each
// segment's start time (the sum of the EXTINF values before it).

#include <cinttypes>
#include <cstdio>
#include <string>

#include "hls/playlist.h"

using namespace wr;

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: hls_dump <playlist.m3u8>\n");
    return 2;
  }
  std::FILE* f = std::fopen(argv[1], "rb");
  if (!f) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  std::string text;
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
  std::fclose(f);

  std::string error;
  if (hls::is_master(text)) {
    auto p = hls::parse_master(text, &error);
    if (!p) {
      std::fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
      return 1;
    }
    std::printf("MASTER playlist, version %d%s\n\n", p->version,
                p->independent_segments ? ", every segment starts with a keyframe (INDEPENDENT-SEGMENTS)" : "");
    std::printf("%10s %10s %10s %6s  %-26s %-6s %s\n", "peak bit/s", "average", "picture", "fps", "codecs", "audio", "media playlist");
    for (const hls::Variant& v : p->variants) {
      std::string size = v.width ? std::to_string(v.width) + "x" + std::to_string(v.height) : "-";
      std::printf("%10" PRIu32 " %10" PRIu32 " %10s %6.2f  %-26s %-6s %s\n", v.bandwidth, v.average_bandwidth, size.c_str(),
                  v.frame_rate, v.codecs.c_str(), v.audio.c_str(), v.uri.c_str());
    }
    if (!p->renditions.empty()) std::printf("\nseparate tracks (EXT-X-MEDIA):\n");
    for (const hls::Rendition& r : p->renditions)
      std::printf("  %-15s group %-6s %-10s %-3s %s %s\n", r.type.c_str(), r.group.c_str(), r.name.c_str(), r.language.c_str(),
                  r.is_default ? "default" : "       ", r.uri.empty() ? "(inside the video segments)" : r.uri.c_str());
    return 0;
  }

  auto p = hls::parse_media(text, &error);
  if (!p) {
    std::fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
    return 1;
  }
  std::printf("MEDIA playlist, version %d\n", p->version);
  std::printf("  state          %s\n", p->ended ? "finished (EXT-X-ENDLIST): nothing will be added"
                                                : "LIVE (no EXT-X-ENDLIST): the player fetches it again every target duration");
  if (!p->type.empty()) std::printf("  type           %s\n", p->type.c_str());
  std::printf("  target         no segment longer than %" PRIu32 " s\n", p->target_duration);
  if (p->map_uri.empty()) {
    std::printf("  init segment   none (EXT-X-MAP missing: MPEG-TS segments, or not playable as fMP4)\n");
  } else if (p->map_range) {
    std::printf("  init segment   %s, bytes %" PRIu64 "–%" PRIu64 "\n", p->map_uri.c_str(), p->map_range->offset,
                p->map_range->offset + p->map_range->length - 1);
  } else {
    std::printf("  init segment   %s\n", p->map_uri.c_str());
  }
  std::printf("  segments       %zu, %.3f s in total%s\n\n", p->segments.size(), p->duration(),
              p->independent_segments ? ", each starts with a keyframe" : "");

  std::printf("%6s %10s %9s  %-22s %s\n", "number", "start s", "lasts s", "bytes", "URL");
  for (size_t i = 0; i < p->segments.size(); i++) {
    if (p->segments.size() > 12 && i == 5) {  // long lists: the first five and the last five
      std::printf("%6s\n", "...");
      i = p->segments.size() - 5;
    }
    const hls::Segment& s = p->segments[i];
    char range[64] = "whole file";
    if (s.range) std::snprintf(range, sizeof range, "%" PRIu64 "–%" PRIu64, s.range->offset, s.range->offset + s.range->length - 1);
    std::printf("%6" PRIu64 " %10.3f %9.3f  %-22s %s%s%s\n", s.sequence, s.start, s.duration, range, s.uri.c_str(),
                s.discontinuity ? "   DISCONTINUITY before it" : "", s.gap ? "   GAP: not available" : "");
  }
  return 0;
}
