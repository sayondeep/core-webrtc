// cmaf_ingest — Step C1.15b: a raw H.264 file in, the uploads of DASH-IF Live
// Media Ingest out — every HTTP request a sender would make, in order, written
// to a folder instead of a network (sending is HTTP/2, C1.16–C1.19).
//
//   ./build-cmaf/cmaf_ingest <in.h264> <out_dir> [options]
//
//     --interface cmaf|dash|hls   DASH-IF Interface-1 (default), Interface-2 DASH or HLS
//     --no-mpd                    Interface-1 without the MPD first
//     --manifests every|ends      Interface-2: manifests after every segment (default) or only at start and end
//     --segment-ms N --chunk-ms N SegmentDuration (default 2000) and ChunkDuration (default 0)
//     --track ID                  the track's id, $RepresentationID$ (default "video")
//     --prefix P/                 a folder in front of every name (e.g. one per recording)
//     --first N                   number of the first segment (default 1)
//     --post                      POST instead of PUT
//     --fps N                     frame rate, if the SPS does not state one (see mp4_mux)
//     --avc3                      sample entry avc3: SPS and PPS also before every keyframe (C1.15c)
//     --epoch                     media time 0 = 1970: frame 0 is captured at the next grid point
//                                 after now, segments are numbered K = time / SegmentDuration (C1.15c)
//     --plain                     segments without prft, cmfl and lmsg (as before C1.15c)
//     --gap A:B                   the camera is silent from A to B seconds: a timer calls fill()
//                                 once per frame time, the frames after B wait for a keyframe (C1.15c2)
//
//   <out_dir>/uploads.txt   one line per request, in order, tab-separated:
//                           number, method, path, content type, body file, extra headers
//   <out_dir>/bodies/0001   the body of each request
//   <out_dir>/tree/...      every path as the receiver holds it at the end (the last
//                           upload of a path wins): serve it, and a player plays it
//
//   ./build-cmaf/cmaf_ingest clip.h264 build-cmaf/ingest_hls --interface hls
//   python3 -m http.server 8000      then  web/hls.html?url=/build-cmaf/ingest_hls/tree/master.m3u8
//
// What a raw file lacks, as in mp4_segment: capture times (frame i is at i / fps)
// and a configured bitrate (one pass over the clip measures the busiest segment).

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "ingest/ingest.h"
#include "ingest_tool.h"

using namespace wr;

namespace {

int usage() {
  std::fprintf(stderr,
               "usage: cmaf_ingest <in.h264> <out_dir> [--interface cmaf|dash|hls] [--no-mpd] [--manifests every|ends]\n"
               "                   [--segment-ms N] [--chunk-ms N] [--track ID] [--prefix P/] [--first N] [--post] [--fps N]\n"
               "                   [--avc3] [--epoch] [--plain] [--gap A:B]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return usage();
  const std::string in_path = argv[1];
  const std::string out = argv[2];
  ingest::IngestConfig config;
  config.segments.segment_ms = 2000;
  std::string track_id = "video";
  double fps = 0;
  bool avc3 = false;
  double gap_from = -1, gap_to = -1;
  for (int i = 3; i < argc; i++) {
    std::string a = argv[i];
    auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--interface") {
      std::string v = value();
      if (v == "cmaf") config.interface = ingest::Interface::cmaf;
      else if (v == "dash") config.interface = ingest::Interface::dash;
      else if (v == "hls") config.interface = ingest::Interface::hls;
      else return usage();
    } else if (a == "--no-mpd") {
      config.cmaf_mpd = false;
    } else if (a == "--manifests") {
      std::string v = value();
      if (v == "every") config.manifest_updates = ingest::ManifestUpdates::every_segment;
      else if (v == "ends") config.manifest_updates = ingest::ManifestUpdates::start_and_end;
      else return usage();
    } else if (a == "--segment-ms") {
      config.segments.segment_ms = uint32_t(std::atoi(value().c_str()));
    } else if (a == "--chunk-ms") {
      config.segments.chunk_ms = uint32_t(std::atoi(value().c_str()));
    } else if (a == "--track") {
      track_id = value();
    } else if (a == "--prefix") {
      config.naming.prefix = value();
    } else if (a == "--first") {
      config.segments.first_segment = std::strtoull(value().c_str(), nullptr, 10);
    } else if (a == "--post") {
      config.method = ingest::Method::post;
    } else if (a == "--avc3") {
      avc3 = true;
    } else if (a == "--epoch") {
      config.epoch_timeline = true;
    } else if (a == "--plain") {
      config.producer_times = config.mark_chunks = config.mark_last = false;
    } else if (a == "--gap") {
      std::string v = value();
      if (std::sscanf(v.c_str(), "%lf:%lf", &gap_from, &gap_to) != 2 || gap_from < 0 || gap_to <= gap_from) return usage();
    } else if (a == "--fps") {
      fps = std::atof(value().c_str());
      if (fps <= 0 || fps > 1000) return usage();
    } else {
      return usage();
    }
  }
  std::string error;
  if (!ingest::IngestSession::validate(config, &error)) {
    std::fprintf(stderr, "bad settings: %s\n", error.c_str());
    return 2;
  }

  // The stream: frames ("a slice ends a frame", as in mp4_mux), and the first SPS and PPS.
  tool::Clip clip;
  if (!tool::read_clip(in_path, fps, avc3, clip, &error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  ingest::TrackConfig track;
  track.id = track_id;
  track.video.avc3 = avc3;
  track.video.sps = clip.sps;
  track.video.pps = clip.pps;
  fps = clip.fps;
  const uint32_t timescale = track.video.timescale;
  // Capture times. On an epoch timeline they are wall-clock times in ticks since 1970: frame 0 at
  // the next segment boundary after now — as a camera whose keyframes are placed on the grid.
  uint64_t base = 0;
  int64_t start_ms = tool::unix_ms();
  if (config.epoch_timeline) {
    const uint64_t seg = uint64_t(config.segments.segment_ms) * timescale / 1000;
    base = (uint64_t(start_ms) * timescale / 1000 / seg + 1) * seg;
    start_ms = int64_t(base * 1000 / timescale);
  }
  const auto time_of = [&](size_t i) { return base + uint64_t(double(i) * timescale / fps + 0.5); };
  track.frame_rate_milli = uint32_t(fps * 1000 + 0.5);
  track.bandwidth = tool::peak_bitrate(clip, config.segments, timescale, time_of);

  tool::FolderSink sink;
  if (!sink.open(out, &error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  ingest::IngestSession session(config, sink);
  bool ok = session.add_track(track, &error) && session.start(time_of(0), start_ms, &error);
  const auto& frames = clip.frames;
  for (size_t i = 0; ok && i < frames.size(); i++) {
    const double seconds = double(i) / fps;
    if (seconds >= gap_from && seconds < gap_to)  // silence: the timer fills up to this frame's time
      ok = session.fill(0, time_of(i) + 1, tool::unix_ms(), &error);
    else
      ok = session.push(0, frames[i].sample.data(), frames[i].sample.size(), time_of(i), frames[i].keyframe, tool::unix_ms(), &error);
  }
  ok = ok && session.finish(time_of(frames.size()), tool::unix_ms(), &error);
  for (const std::string& p : session.problems()) std::printf("PROBLEM: %s\n", p.c_str());
  if (!ok) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  std::printf("%" PRIu64 " uploads; %s, %dx%d, %.3f fps, %u bit/s at the busiest segment -> %s\n", session.uploads(),
              track.id.c_str(), clip.width, clip.height, fps, track.bandwidth, sink.list_path().string().c_str());
  return 0;
}
