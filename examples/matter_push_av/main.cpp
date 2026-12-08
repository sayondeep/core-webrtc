// matter_push_av — Step C1.15e: a raw H.264 file uploaded as Matter's Push AV
// Stream Transport would upload it — every request, in order, written to a
// folder (like cmaf_ingest) for apps/ingest_push.sh to replay.
//
//   ./build-cmaf/matter_push_av <in.h264> <out_dir> [options]
//
//     --interface 1|dash|hls   CMAFInterface: Interface-1, Interface-2 DASH or HLS (default 1)
//     --segment-ms N           SegmentDuration (default 4000)
//     --chunk-ms N             ChunkDuration (default 0)
//     --stream NAME            VideoStreamName (default "video")
//     --streams N              that many video streams of the same clip: video1, video2, ...
//     --session-seconds N      a session's length (default 300: five minutes)
//     --first-session N        SessionNumber of the first session (default 1)
//     --fps N                  frame rate, if the SPS does not state one
//     --reference-server       every adaptation to Matter's reference server (push_av_server, a
//                              certification tool — never for production): HLS playlists as it
//                              checks them (no type, then VOD) instead of the spec's EVENT (C1.15f)
//     --upstream-style         segments and MPD as upstream's Linux camera uploads them (FFmpeg):
//                              a sidx per segment, the last MPD with one nominal duration (C1.25c)
//
// The file plays as a camera: frame i is captured at start + i / fps, and the
// wall clock moves with it — so sessions roll over after N seconds of video.

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "../../apps/ingest_tool.h"
#include "matter_push_av.h"

using namespace wr;
using namespace matter_push_av;

namespace {

int usage() {
  std::fprintf(stderr,
               "usage: matter_push_av <in.h264> <out_dir> [--interface 1|dash|hls] [--segment-ms N] [--chunk-ms N]\n"
               "                      [--stream NAME] [--streams N] [--session-seconds N] [--first-session N] [--fps N]\n"
               "                      [--reference-server] [--upstream-style]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return usage();
  const std::string in_path = argv[1], out = argv[2];
  TransportConfig config;
  std::string name = "video";
  int streams = 1;
  double fps = 0;
  for (int i = 3; i < argc; i++) {
    std::string a = argv[i];
    auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--interface") {
      std::string v = value();
      if (v == "1") config.options.interface = CmafInterface::interface1;
      else if (v == "dash") config.options.interface = CmafInterface::interface2_dash;
      else if (v == "hls") config.options.interface = CmafInterface::interface2_hls;
      else return usage();
    } else if (a == "--segment-ms") {
      config.options.segment_duration_ms = uint16_t(std::atoi(value().c_str()));
    } else if (a == "--chunk-ms") {
      config.options.chunk_duration_ms = uint16_t(std::atoi(value().c_str()));
    } else if (a == "--stream") {
      name = value();
    } else if (a == "--streams") {
      streams = std::atoi(value().c_str());
      if (streams < 1 || streams > 4) return usage();
    } else if (a == "--session-seconds") {
      config.max_session_ms = uint32_t(std::atoi(value().c_str())) * 1000;
    } else if (a == "--first-session") {
      config.session_number = std::strtoull(value().c_str(), nullptr, 10);
    } else if (a == "--fps") {
      fps = std::atof(value().c_str());
    } else if (a == "--reference-server") {
      config.reference_server = true;
    } else if (a == "--upstream-style") {
      config.upstream_style = true;
    } else {
      return usage();
    }
  }

  std::string error;
  tool::Clip clip;
  if (!tool::read_clip(in_path, fps, false, clip, &error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  const uint32_t timescale = 90000;
  const auto time_of = [&](size_t i) { return uint64_t(double(i) * timescale / clip.fps + 0.5); };
  ingest::TrackConfig track;
  track.video.sps = clip.sps;
  track.video.pps = clip.pps;
  track.frame_rate_milli = uint32_t(clip.fps * 1000 + 0.5);
  mp4::SegmenterConfig sc;
  sc.segment_ms = config.options.segment_duration_ms;
  sc.chunk_ms = config.options.chunk_duration_ms;
  track.bandwidth = tool::peak_bitrate(clip, sc, timescale, time_of);
  for (int s = 0; s < streams; s++) {
    VideoStream v;
    v.name = streams == 1 ? name : name + std::to_string(s + 1);
    v.track = track;
    v.track.video.track_id = uint32_t(s + 1);
    config.video.push_back(v);
  }
  if (!Transport::validate(config, &error)) {
    std::fprintf(stderr, "bad settings: %s\n", error.c_str());
    return 2;
  }

  tool::FolderSink sink;
  if (!sink.open(out, &error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  Transport transport(config, sink);
  const int64_t start_ms = tool::unix_ms();
  const auto clock = [&](uint64_t t) { return start_ms + int64_t(t * 1000 / timescale); };  // the camera's wall clock
  bool ok = transport.start(time_of(0), clock(time_of(0)), &error);
  for (size_t i = 0; ok && i < clip.frames.size(); i++)
    for (int s = 0; ok && s < streams; s++)
      ok = transport.push(size_t(s), clip.frames[i].sample.data(), clip.frames[i].sample.size(), time_of(i), clip.frames[i].keyframe,
                          clock(time_of(i)), &error);
  const uint64_t end = time_of(clip.frames.size());
  ok = ok && transport.finish(end, clock(end), &error);
  for (const std::string& p : transport.problems()) std::printf("PROBLEM: %s\n", p.c_str());
  if (!ok) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  std::printf("%" PRIu64 " session(s), the last session_%" PRIu64 "; %d stream(s) of %dx%d at %.3f fps -> %s\n", transport.sessions(),
              transport.session_number(), streams, clip.width, clip.height, clip.fps, sink.list_path().string().c_str());
  return 0;
}
