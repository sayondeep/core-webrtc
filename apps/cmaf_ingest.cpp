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

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "ingest/ingest.h"
#include "mp4/avc.h"
#include "mp4/init_segment.h"
#include "mp4/segmenter.h"

using namespace wr;
namespace fs = std::filesystem;

namespace {

bool write_file(const fs::path& path, const Bytes& body) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::FILE* f = std::fopen(path.string().c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(body.data(), 1, body.size(), f) == body.size();
  return std::fclose(f) == 0 && ok;
}

// Every upload becomes a body file, a line in uploads.txt, and the current
// state of its path in tree/.
class FolderSink : public ingest::UploadSink {
 public:
  FolderSink(fs::path dir, std::FILE* list) : dir_(std::move(dir)), list_(list) {}
  bool upload(ingest::Upload&& u, std::string* error) override {
    n_++;
    char body_name[32];
    std::snprintf(body_name, sizeof body_name, "bodies/%04u", n_);
    if (!write_file(dir_ / body_name, u.body) || !write_file(dir_ / "tree" / u.path, u.body)) {
      *error = "cannot write " + (dir_ / "tree" / u.path).string();
      return false;
    }
    const char* method = u.method == ingest::Method::put ? "PUT" : "POST";
    std::string headers;
    for (const auto& h : u.headers) headers += "\t" + h.first + ": " + h.second;
    std::fprintf(list_, "%u\t%s\t%s\t%s\t%s%s\n", n_, method, u.path.c_str(), u.content_type.c_str(), body_name, headers.c_str());
    std::printf("%4u  %-4s %-40s %-32s %8zu bytes%s\n", n_, method, u.path.c_str(), u.content_type.c_str(), u.body.size(),
                headers.c_str());
    return true;
  }

 private:
  fs::path dir_;
  std::FILE* list_;
  unsigned n_ = 0;
};

// Only measures: the bitrate of the busiest segment.
struct RateSink : mp4::SegmentSink {
  uint32_t timescale = 90000;
  double peak = 0;
  void on_segment_start(uint64_t, uint64_t) override {}
  void on_bytes(const uint8_t*, size_t) override {}
  void on_segment_end(const mp4::SegmentInfo& s) override {
    double rate = double(s.bytes) * 8 * timescale / double(s.duration);
    if (rate > peak) peak = rate;
  }
};

int64_t unix_ms() {
  return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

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
  const fs::path out = argv[2];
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
  std::vector<uint8_t> in;
  if (std::FILE* f = std::fopen(in_path.c_str(), "rb")) {
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) in.insert(in.end(), buf, buf + n);
    std::fclose(f);
  } else {
    std::fprintf(stderr, "cannot open %s\n", in_path.c_str());
    return 1;
  }
  struct Frame {
    Bytes sample;
    bool keyframe;
  };
  std::vector<Frame> frames;
  ingest::TrackConfig track;
  track.id = track_id;
  track.video.avc3 = avc3;
  {
    const uint8_t* begin = nullptr;
    for (const mp4::Nal& n : mp4::split_annex_b(in.data(), in.size())) {
      if (!begin) begin = n.data - 3;
      if (n.type() == 7 && track.video.sps.empty()) track.video.sps.assign(n.data, n.data + n.size);
      if (n.type() == 8 && track.video.pps.empty()) track.video.pps.assign(n.data, n.data + n.size);
      if (n.type() == 1 || n.type() == 5) {
        Frame f;
        mp4::FrameNals found;
        mp4::annex_b_to_sample(begin, size_t(n.data + n.size - begin), f.sample, &found, avc3);  // avc3: keep SPS/PPS
        f.keyframe = found.keyframe;
        frames.push_back(std::move(f));
        begin = nullptr;
      }
    }
  }
  if (frames.empty() || !frames[0].keyframe || track.video.sps.empty() || track.video.pps.empty()) {
    std::fprintf(stderr, "%s: the stream must start with SPS, PPS and a keyframe\n", in_path.c_str());
    return 1;
  }
  auto sps = mp4::read_sps(track.video.sps, &error);
  if (!sps) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  if (fps == 0) fps = sps->frame_rate();
  if (fps <= 0 || fps > 1000) {
    std::fprintf(stderr, "the SPS states no frame rate: give one with --fps\n");
    return 2;
  }
  const uint32_t timescale = track.video.timescale;
  // Capture times. On an epoch timeline they are wall-clock times in ticks since 1970: frame 0 at
  // the next segment boundary after now — as a camera whose keyframes are placed on the grid.
  uint64_t base = 0;
  int64_t start_ms = unix_ms();
  if (config.epoch_timeline) {
    const uint64_t seg = uint64_t(config.segments.segment_ms) * timescale / 1000;
    base = (uint64_t(start_ms) * timescale / 1000 / seg + 1) * seg;
    start_ms = int64_t(base * 1000 / timescale);
  }
  const auto time_of = [&](size_t i) { return base + uint64_t(double(i) * timescale / fps + 0.5); };
  track.frame_rate_milli = uint32_t(fps * 1000 + 0.5);
  {  // A camera states its configured bitrate; a file has none: measure the busiest segment.
    RateSink rate;
    rate.timescale = timescale;
    mp4::SegmenterConfig sc = config.segments;
    mp4::Segmenter measure(sc, rate);
    for (size_t i = 0; i < frames.size(); i++)
      measure.push(frames[i].sample.data(), frames[i].sample.size(), time_of(i), frames[i].keyframe);
    measure.finish(time_of(frames.size()));
    track.bandwidth = uint32_t(rate.peak + 0.5);
  }

  // A fresh output folder (only what this tool wrote before is removed).
  std::error_code ec;
  if (fs::exists(out / "uploads.txt")) {
    fs::remove_all(out / "tree", ec);
    fs::remove_all(out / "bodies", ec);
  }
  fs::create_directories(out, ec);
  std::FILE* list = std::fopen((out / "uploads.txt").string().c_str(), "w");
  if (!list) {
    std::fprintf(stderr, "cannot write into %s\n", out.string().c_str());
    return 1;
  }
  FolderSink sink(out, list);
  ingest::IngestSession session(config, sink);
  bool ok = session.add_track(track, &error) && session.start(time_of(0), start_ms, &error);
  for (size_t i = 0; ok && i < frames.size(); i++) {
    const double seconds = double(i) / fps;
    if (seconds >= gap_from && seconds < gap_to)  // silence: the timer fills up to this frame's time
      ok = session.fill(0, time_of(i) + 1, unix_ms(), &error);
    else
      ok = session.push(0, frames[i].sample.data(), frames[i].sample.size(), time_of(i), frames[i].keyframe, unix_ms(), &error);
  }
  ok = ok && session.finish(time_of(frames.size()), unix_ms(), &error);
  std::fclose(list);
  for (const std::string& p : session.problems()) std::printf("PROBLEM: %s\n", p.c_str());
  if (!ok) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  std::printf("%" PRIu64 " uploads; %s, %dx%d, %.3f fps, %u bit/s at the busiest segment -> %s\n", session.uploads(),
              track.id.c_str(), sps->width(), sps->height(), fps, track.bandwidth, (out / "uploads.txt").string().c_str());
  return 0;
}
