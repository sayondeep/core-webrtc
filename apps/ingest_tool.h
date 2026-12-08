// ingest_tool.h — what the upload tools share (cmaf_ingest, C1.15b; the Matter
// example, C1.15e): a raw H.264 file as frames, and a "receiver" that is a folder.
//
// Tooling, not product: a camera hands the recorder frames with capture times
// and a configured bitrate; a file has neither, so these helpers make them up
// (frame i is at i / fps; the bitrate is the busiest segment's).

#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "ingest/ingest.h"
#include "mp4/avc.h"
#include "mp4/init_segment.h"
#include "mp4/segmenter.h"

namespace wr::tool {

namespace fs = std::filesystem;

inline int64_t unix_ms() {
  return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

inline bool write_file(const fs::path& path, const Bytes& body) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::FILE* f = std::fopen(path.string().c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(body.data(), 1, body.size(), f) == body.size();
  return std::fclose(f) == 0 && ok;
}

// A raw H.264 file: its frames as MP4 samples, and its first SPS and PPS.
struct Clip {
  struct Frame {
    Bytes sample;
    bool keyframe = false;
  };
  std::vector<Frame> frames;
  Bytes sps, pps;
  double fps = 0;  // from --fps, else the SPS's VUI
  int width = 0, height = 0;
};

// "A slice ends a frame" (as mp4_mux). `keep_parameter_sets`: for avc3, SPS and
// PPS stay in the samples. `fps` 0: take the SPS's. False (and why) for a stream
// that does not start with SPS, PPS and a keyframe, or states no frame rate.
inline bool read_clip(const std::string& path, double fps, bool keep_parameter_sets, Clip& clip, std::string* error) {
  std::vector<uint8_t> in;
  if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) in.insert(in.end(), buf, buf + n);
    std::fclose(f);
  } else {
    return *error = "cannot open " + path, false;
  }
  const uint8_t* begin = nullptr;
  for (const mp4::Nal& n : mp4::split_annex_b(in.data(), in.size())) {
    if (!begin) begin = n.data - 3;
    if (n.type() == 7 && clip.sps.empty()) clip.sps.assign(n.data, n.data + n.size);
    if (n.type() == 8 && clip.pps.empty()) clip.pps.assign(n.data, n.data + n.size);
    if (n.type() == 1 || n.type() == 5) {
      Clip::Frame f;
      mp4::FrameNals found;
      mp4::annex_b_to_sample(begin, size_t(n.data + n.size - begin), f.sample, &found, keep_parameter_sets);
      f.keyframe = found.keyframe;
      clip.frames.push_back(std::move(f));
      begin = nullptr;
    }
  }
  if (clip.frames.empty() || !clip.frames[0].keyframe || clip.sps.empty() || clip.pps.empty())
    return *error = path + ": the stream must start with SPS, PPS and a keyframe", false;
  auto sps = mp4::read_sps(clip.sps, error);
  if (!sps) return false;
  clip.width = sps->width(), clip.height = sps->height();
  clip.fps = fps > 0 ? fps : sps->frame_rate();
  if (clip.fps <= 0 || clip.fps > 1000) return *error = "the SPS states no frame rate: give one with --fps", false;
  return true;
}

// The bitrate of the busiest segment, as a camera would state its configured one.
// `time_of(i)`: frame i's decode time.
template <typename TimeOf>
uint32_t peak_bitrate(const Clip& clip, mp4::SegmenterConfig segments, uint32_t timescale, TimeOf time_of) {
  struct RateSink : mp4::SegmentSink {
    uint32_t timescale = 90000;
    double peak = 0;
    void on_segment_start(uint64_t, uint64_t) override {}
    void on_bytes(const uint8_t*, size_t) override {}
    void on_segment_end(const mp4::SegmentInfo& s) override {
      double rate = double(s.bytes) * 8 * timescale / double(s.duration);
      if (rate > peak) peak = rate;
    }
  } rate;
  rate.timescale = timescale;
  segments.timescale = timescale;
  segments.grid_origin.reset();
  mp4::Segmenter measure(segments, rate);
  for (size_t i = 0; i < clip.frames.size(); i++)
    measure.push(clip.frames[i].sample.data(), clip.frames[i].sample.size(), time_of(i), clip.frames[i].keyframe);
  measure.finish(time_of(clip.frames.size()));
  return uint32_t(rate.peak + 0.5);
}

// The receiver as a folder. Every upload becomes a body file, a line in
// uploads.txt (number, method, path, content type, body file, extra headers —
// what ingest_push.sh replays), and the current state of its path in tree/.
class FolderSink : public ingest::UploadSink {
 public:
  // Starts a fresh folder (only what such a tool wrote before is removed).
  bool open(const fs::path& dir, std::string* error) {
    dir_ = dir;
    std::error_code ec;
    if (fs::exists(dir / "uploads.txt")) {
      fs::remove_all(dir / "tree", ec);
      fs::remove_all(dir / "bodies", ec);
    }
    fs::create_directories(dir, ec);
    list_ = std::fopen((dir / "uploads.txt").string().c_str(), "w");
    if (!list_) return *error = "cannot write into " + dir.string(), false;
    return true;
  }
  ~FolderSink() override {
    if (list_) std::fclose(list_);
  }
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
    std::fflush(list_);
    std::printf("%4u  %-4s %-40s %-32s %8zu bytes%s\n", n_, method, u.path.c_str(), u.content_type.c_str(), u.body.size(),
                headers.c_str());
    return true;
  }
  fs::path list_path() const { return dir_ / "uploads.txt"; }

 private:
  fs::path dir_;
  std::FILE* list_ = nullptr;
  unsigned n_ = 0;
};

}  // namespace wr::tool
