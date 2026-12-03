// mp4_segment — Steps C1.10–C1.11: a raw H.264 file in, the files of a Push AV
// session (Interface-2 HLS) out, in the folder layout the spec prescribes.
//
//   ./build-pushav/mp4_segment <in.h264> <width> <height> <fps> <session_dir> [segment_ms] [chunk_ms]
//
//   <session_dir>/index.m3u8                 the multivariant playlist      (upload 1)
//   <session_dir>/video/index.m3u8           the media playlist             (upload 2: initial; upload 5: final)
//   <session_dir>/video/video.init           the init segment               (upload 3)
//   <session_dir>/video/segment_1001.m4s     the media segments             (upload 4, with X-EXTINF-duration)
//   <session_dir>/video/pieces.json          the list web/mse.html reads    (ours, not part of Push AV)
//
// segment_ms and chunk_ms are Matter's SegmentDuration and ChunkDuration
// (defaults 4000 and 0). The frames go through the same Segmenter and playlist
// writer the recorder uses.
//
//   ./build-pushav/cmaf_check <session_dir>/video/video.init <session_dir>/video/segment_*.m4s
//   ./build-pushav/hls_dump <session_dir>/video/index.m3u8
//   web/hls.html?url=/<session_dir>/index.m3u8

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <sys/stat.h>

#include "hls/playlist_writer.h"
#include "mp4/avc.h"
#include "mp4/init_segment.h"
#include "mp4/segmenter.h"

using namespace wr;

namespace {

// Writes each segment to its own file as the bytes arrive.
class FileSink : public mp4::SegmentSink {
 public:
  FileSink(std::string dir, uint32_t timescale, const hls::MediaPlaylistConfig& playlist_config)
      : playlist(playlist_config), dir_(std::move(dir)), timescale_(timescale) {}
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
    // What the recorder does at the end of every segment: one playlist entry, and the
    // same duration text for the upload's X-EXTINF-duration header.
    playlist.add_segment(name_, s.duration);
    std::printf("video/%-18s %7zu bytes  %3" PRIu32 " frames  %2" PRIu32 " chunk(s)  first bytes after %.3f s   X-EXTINF-duration: %s\n",
                name_.c_str(), s.bytes, s.frames, s.chunks, first_bytes_at_ - start,
                hls::format_duration(s.duration, timescale_).c_str());
    double bits_per_second = double(s.bytes) * 8 / length;
    if (bits_per_second > peak_bitrate) peak_bitrate = bits_per_second;
    char row[200];
    std::snprintf(row, sizeof row, "%s    {\"file\": \"%s\", \"start\": %.6f, \"duration\": %.6f, \"keyframe\": true}",
                  json.empty() ? "" : ",\n", name_.c_str(), start, length);
    json += row;
    total_bytes += s.bytes;
    chunks += s.chunks;
  }

  hls::MediaPlaylistWriter playlist;
  double peak_bitrate = 0;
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

  // session_dir/video/ holds the track; the playlist's URIs are relative to it.
  const std::string track_dir = dir + "/video";
  mkdir(dir.c_str(), 0755);
  mkdir(track_dir.c_str(), 0755);
  hls::MediaPlaylistConfig pc;
  pc.init_uri = "video.init";
  pc.timescale = config.timescale;
  pc.target_duration = (sc.segment_ms + 999) / 1000;  // SegmentDuration, rounded up to whole seconds
  pc.media_sequence = sc.first_segment;
  FileSink sink(track_dir, config.timescale, pc);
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
      // Upload 2 of the spec's order: the initial media playlist — EVENT, no segments yet.
      // (The same file is written again at the end, complete: upload 5.)
      std::string initial = sink.playlist.initial();
      if (!write_file(track_dir + "/index.m3u8", reinterpret_cast<const uint8_t*>(initial.data()), initial.size()) ||
          !write_file(track_dir + "/video.init", init.data(), init.size())) {
        std::fprintf(stderr, "cannot write into %s\n", track_dir.c_str());
        return 1;
      }
      std::printf("SegmentDuration %" PRIu32 " ms, ChunkDuration %" PRIu32 " ms\n", sc.segment_ms, sc.chunk_ms);
      std::printf("video/%-18s %7zu bytes  the initial media playlist: EVENT, no segments\n", "index.m3u8", initial.size());
      std::printf("video/%-18s %7zu bytes  %s, %dx%d\n", "video.init", init.size(), codec.c_str(), width, height);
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
  write_file(track_dir + "/pieces.json", reinterpret_cast<const uint8_t*>(json.data()), json.size());

  // Upload 5: the media playlist again, now with every segment and ENDLIST.
  std::string final_playlist = sink.playlist.final();
  write_file(track_dir + "/index.m3u8", reinterpret_cast<const uint8_t*>(final_playlist.data()), final_playlist.size());
  std::printf("video/%-18s %7zu bytes  the final media playlist: %zu segments, ENDLIST%s\n", "index.m3u8", final_playlist.size(),
              sink.playlist.segments(), sink.playlist.target_exceeded() ? "  (a segment exceeded the target duration!)" : "");

  // Upload 1: the multivariant playlist. A camera writes it FIRST, from the encoder's
  // configured bitrate; a file has no such setting, so here it is the busiest segment's rate.
  hls::VariantStream variant;
  variant.uri = "video/index.m3u8";
  variant.bandwidth = uint32_t(sink.peak_bitrate + 0.5);
  variant.codecs = codec;
  variant.width = uint32_t(width);
  variant.height = uint32_t(height);
  variant.frame_rate_milli = uint32_t(fps * 1000 + 0.5);
  std::string multivariant;
  if (!hls::write_multivariant_playlist({variant}, multivariant, &error) ||
      !write_file(dir + "/index.m3u8", reinterpret_cast<const uint8_t*>(multivariant.data()), multivariant.size())) {
    std::fprintf(stderr, "multivariant playlist: %s\n", error.c_str());
    return 1;
  }
  std::printf("%-24s %7zu bytes  the multivariant playlist\n", "index.m3u8", multivariant.size());
  std::printf("%zu frames, %zu bytes of video; boxes in the segments %zu bytes (%.2f %%), %" PRIu32 " chunks\n", frames.size(),
              media, sink.total_bytes - media, 100.0 * double(sink.total_bytes - media) / double(sink.total_bytes), sink.chunks);
  std::printf("most video held at once: %zu bytes (%.1f %% of the recording)\n", segmenter.peak_buffered(),
              100.0 * double(segmenter.peak_buffered()) / double(media));
  return 0;
}
