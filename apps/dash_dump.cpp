// dash_dump — Step C1.7: read a DASH manifest and compute what a player computes.
//
//   curl -o bbb.mpd https://dash.akamaized.net/akamai/bbb_30fps/bbb_30fps.mpd
//   ./build-pushav/dash_dump bbb.mpd
//
// Prints the levels (Period, AdaptationSet, Representation) and, for the
// smallest Representation of each set, the segment list the template stands
// for: URL, start and duration of every segment — none of which is written
// in the file.

#include <cinttypes>
#include <cstdio>
#include <string>

#include "dash/mpd.h"

using namespace wr;

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: dash_dump <manifest.mpd>\n");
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
  auto mpd = dash::parse_mpd(text, &error);
  if (!mpd) {
    std::fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
    return 1;
  }
  std::printf("MPD  %s", mpd->dynamic ? "dynamic: LIVE, the player fetches the manifest again"
                                      : "static: finished, nothing will be added");
  if (mpd->duration > 0) std::printf(" · %.3f s", mpd->duration);
  if (!mpd->base_url.empty()) std::printf(" · BaseURL %s", mpd->base_url.c_str());
  std::printf("\n");

  int status = 0;
  for (const dash::Period& period : mpd->periods) {
    std::printf("\nPeriod %s  starts at %.3f s", period.id.empty() ? "(no id)" : period.id.c_str(), period.start);
    if (period.duration > 0) std::printf(", lasts %.3f s", period.duration);
    std::printf("\n");
    for (const dash::AdaptationSet& set : period.sets) {
      std::printf("\n  AdaptationSet %s%s\n", set.content_type.c_str(),
                  set.starts_with_keyframe ? " · every segment starts with a keyframe" : "");
      const dash::Representation* smallest = nullptr;
      for (const dash::Representation& r : set.representations) {
        std::string size = r.width ? std::to_string(r.width) + "x" + std::to_string(r.height) : "";
        std::printf("    Representation %-28s %9" PRIu32 " bit/s  %-9s %s; codecs=\"%s\"\n", r.id.c_str(), r.bandwidth,
                    size.c_str(), r.mime_type.c_str(), r.codecs.c_str());
        if (!smallest || r.bandwidth < smallest->bandwidth) smallest = &r;
      }
      if (!smallest) continue;

      const dash::Representation& r = *smallest;
      const dash::SegmentTemplate& t = r.segments;
      auto segments = dash::list_segments(r, period.duration, &error);
      if (!segments) {
        std::printf("\n    %s: %s\n", r.id.c_str(), error.c_str());
        status = 1;
        continue;
      }
      std::printf("\n    segments of %s\n", r.id.c_str());
      std::printf("      template   %s\n", t.media.c_str());
      if (t.timeline.empty())
        std::printf("      times      fixed: %" PRIu64 " / %" PRIu64 " = %.4f s each\n", t.duration, t.timescale,
                    double(t.duration) / double(t.timescale));
      else
        std::printf("      times      SegmentTimeline: %zu <S> entries, timescale %" PRIu64 "\n", t.timeline.size(), t.timescale);
      auto init = dash::expand_template(t.initialization, r, 0, 0, &error);
      std::printf("      init       %s\n", init ? init->c_str() : error.c_str());
      std::printf("      %7s %12s %10s %9s  %s\n", "$Number$", "$Time$", "start s", "lasts s", "URL");
      for (size_t i = 0; i < segments->size(); i++) {
        if (segments->size() > 8 && i == 3) {  // long lists: the first three and the last three
          std::printf("      %7s\n", "...");
          i = segments->size() - 3;
        }
        const dash::SegmentRef& s = (*segments)[i];
        std::printf("      %7" PRIu64 " %12" PRIu64 " %10.3f %9.3f  %s\n", s.number, s.time, s.start, s.duration, s.url.c_str());
      }
      std::printf("      %zu segments\n", segments->size());
    }
  }
  return status;
}
