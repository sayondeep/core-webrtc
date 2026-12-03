// mp4_segment — Step C1.10: a raw H.264 file in, the files a Push AV upload consists of out.
//
//   ./build-pushav/mp4_segment <in.h264> <width> <height> <fps> <out_dir> [segment_ms] [chunk_ms]
//
//   <out_dir>/video.init          the init segment            (Push AV: <track>/<track>.init)
//   <out_dir>/segment_1001.m4s    the media segments          (Push AV: <track>/segment_<n>.m4s)
//   <out_dir>/pieces.json         the list web/mse.html reads (ours, not part of Push AV)
//
// segment_ms and chunk_ms are Matter's SegmentDuration and ChunkDuration
// (defaults 4000 and 0). The frames go through the same Segmenter the recorder
// uses; the tool notes when the first bytes of each segment became available.
//
//   ./build-pushav/cmaf_check <out_dir>/video.init <out_dir>/segment_*.m4s

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "mp4/avc.h"
#include "mp4/init_segment.h"
#include "mp4/segmenter.h"

using namespace wr;

namespace {

// Writes each segment to its own file as the bytes arrive.
class FileSink : public mp4::SegmentSink {
 public:
  FileSink(std::string dir, uint32_t timescale) : dir_(std::move(dir)), timescale_(timescale) {}
  void set_time(double seconds) { now_ = seconds; }

  void on_segment_start(uint64_t number, uint64_t) override {
    name_ = "segment_" + std::to_string(number) + ".m4s";
    file_ = std::fopen((dir_ + "/" + name_).c_str(), "wb");
    if (!file_) failed = true;
    first_bytes_at_ = -1;
  }
  void on_bytes(const uint8_t* data, size_t size) override {
    if (file_ && std::fwrite(data, 1, size, file_) != size) failed = true;
    if (first_bytes_at_ < 0 && size > 100) first_bytes_at_ = now_;  // past the styp: the first chunk
  }
  void on_segment_end(const mp4::SegmentInfo& s) override {
    if (file_ && std::fclose(file_) != 0) failed = true;
    file_ = nullptr;
    double start = double(s.start) / timescale_, length = double(s.duration) / timescale_;
    std::printf("%-18s %7zu bytes  %3" PRIu32 " frames  %2" PRIu32 " chunk(s)  %7.3f s + %.3f s   first bytes out %.3f s after its start\n",
                name_.c_str(), s.bytes, s.frames, s.chunks, start, length, first_bytes_at_ - start);
    char row[200];
    std::snprintf(row, sizeof row, "%s    {\"file\": \"%s\", \"start\": %.6f, \"duration\": %.6f, \"keyframe\": true}",
                  json.empty() ? "" : ",\n", name_.c_str(), start, length);
    json += row;
    total_bytes += s.bytes;
    chunks += s.chunks;
  }

  std::string json;
  size_t total_bytes = 0;
  uint32_t chunks = 0;
  bool failed = false;

 private:
  std::string dir_, name_;
  uint32_t timescale_;
  std::FILE* file_ = nullptr;
  double now_ = 0, first_bytes_at_ = -1;
};

bool write_file(const std::string& path, const uint8_t* data, size_t size) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(data, 1, size, f) == size;
  return std::fclose(f) == 0 && ok;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 6 || argc > 8) {
    std::fprintf(stderr, "usage: mp4_segment <in.h264> <width> <height> <fps> <out_dir> [segment_ms] [chunk_ms]\n");
    return 2;
  }
  const int width = std::atoi(argv[2]), height = std::atoi(argv[3]);
  const double fps = std::atof(argv[4]);
  const std::string dir = argv[5];
  mp4::SegmenterConfig sc;
  if (argc > 6) sc.segment_ms = uint32_t(std::atoi(argv[6]));
  if (argc > 7) sc.chunk_ms = uint32_t(std::atoi(argv[7]));
  std::string error;
  if (width <= 0 || width > 65535 || height <= 0 || height > 65535 || fps <= 0 || fps > 1000 ||
      !mp4::Segmenter::validate(sc, &error)) {
    std::fprintf(stderr, "bad arguments%s%s\n", error.empty() ? "" : ": ", error.c_str());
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

  // Frames: runs of NAL units ending with a slice (one slice per frame; see mp4_mux).
  struct Span {
    const uint8_t* begin;
    const uint8_t* end;
  };
  std::vector<Span> frames;
  const uint8_t* begin = nullptr;
  for (const mp4::Nal& n : mp4::split_annex_b(in.data(), in.size())) {
    if (!begin) begin = n.data - 3;
    if (n.type() == 1 || n.type() == 5) {
      frames.push_back({begin, n.data + n.size});
      begin = nullptr;
    }
  }
  if (frames.empty()) {
    std::fprintf(stderr, "%s: no H.264 picture found\n", argv[1]);
    return 1;
  }

  mp4::VideoTrackConfig config;
  config.width = uint16_t(width);
  config.height = uint16_t(height);
  sc.timescale = config.timescale;
  const auto time_of = [&](size_t i) { return uint64_t(double(i) * config.timescale / fps + 0.5); };

  FileSink sink(dir, config.timescale);
  mp4::Segmenter segmenter(sc, sink);
  std::string codec;
  size_t media = 0;
  for (size_t i = 0; i < frames.size(); i++) {
    Bytes sample;
    mp4::FrameNals found;
    mp4::annex_b_to_sample(frames[i].begin, size_t(frames[i].end - frames[i].begin), sample, &found);
    if (i == 0) {
      config.sps = found.sps;
      config.pps = found.pps;
      Bytes init, avcc;
      if (!found.keyframe || !mp4::write_init_segment(config, init, &error) ||
          !mp4::write_avc_config(config.sps, config.pps, avcc, &error)) {
        std::fprintf(stderr, "the stream must start with SPS, PPS and a keyframe (%s)\n", error.c_str());
        return 1;
      }
      auto parsed = mp4::read_avc_config(avcc.data(), avcc.size());
      codec = parsed ? mp4::codec_string(*parsed) : "";
      if (!write_file(dir + "/video.init", init.data(), init.size())) {
        std::fprintf(stderr, "cannot write into %s (the folder must exist)\n", dir.c_str());
        return 1;
      }
      std::printf("SegmentDuration %" PRIu32 " ms, ChunkDuration %" PRIu32 " ms\n", sc.segment_ms, sc.chunk_ms);
      std::printf("%-18s %7zu bytes  %s, %dx%d\n", "video.init", init.size(), codec.c_str(), width, height);
    }
    sink.set_time(double(time_of(i)) / config.timescale);  // "now" = the capture time of the frame coming in
    if (!segmenter.push(sample.data(), sample.size(), time_of(i), found.keyframe, &error)) {
      std::fprintf(stderr, "frame %zu: %s\n", i + 1, error.c_str());
      return 1;
    }
    media += sample.size();
  }
  sink.set_time(double(time_of(frames.size())) / config.timescale);
  if (!segmenter.finish(time_of(frames.size()), &error) || sink.failed) {
    std::fprintf(stderr, "%s\n", sink.failed ? "cannot write a segment file" : error.c_str());
    return 1;
  }

  std::string json = "{\n  \"mime\": \"video/mp4; codecs=\\\"" + codec + "\\\"\",\n  \"init\": \"video.init\",\n  \"segments\": [\n" +
                     sink.json + "\n  ]\n}\n";
  write_file(dir + "/pieces.json", reinterpret_cast<const uint8_t*>(json.data()), json.size());
  std::printf("%zu frames, %zu bytes of video; boxes in the segments %zu bytes (%.2f %%), %" PRIu32 " chunks\n", frames.size(),
              media, sink.total_bytes - media, 100.0 * double(sink.total_bytes - media) / double(sink.total_bytes), sink.chunks);
  std::printf("most video held at once: %zu bytes (%.1f %% of the recording)\n", segmenter.peak_buffered(),
              100.0 * double(segmenter.peak_buffered()) / double(media));
  return 0;
}
