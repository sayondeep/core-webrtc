// mp4_segment — Steps C1.10–C1.12: a raw H.264 file in, one set of CMAF segments
// out, described TWICE — for HLS and for DASH — in the folder layout of a Matter
// Push AV session. (That layout and the numbering from 1001 are the Matter
// choices this tool still makes; they move to examples/matter_push_av in C1.15.)
//
//   ./build-cmaf/mp4_segment <in.h264> <session_dir> [segment_ms] [chunk_ms] [live_seconds] [--fps N]
//
//   <session_dir>/index.m3u8                 the multivariant playlist      (upload 1)
//   <session_dir>/video/index.m3u8           the media playlist             (upload 2: initial; upload 5: final)
//   <session_dir>/video/video.init           the init segment               (upload 3)
//   <session_dir>/video/segment_1001.m4s     the media segments             (upload 4, with X-EXTINF-duration)
//   <session_dir>/index.mpd                  the DASH manifest: dynamic while live, static with a
//                                            SegmentTimeline at the end — the same segment files
//   <session_dir>/video/pieces.json          the list web/mse.html reads    (ours, not part of Push AV)
//
// segment_ms and chunk_ms are Matter's SegmentDuration and ChunkDuration
// (defaults 4000 and 0). The frames go through the same Segmenter and playlist
// writer the recorder uses. Picture size from the SPS; the frame rate from its
// VUI timing, or --fps when there is none (see mp4_mux) (C1.15a).
//
// With live_seconds the file is REPLAYED AS IF IT WERE A CAMERA: the clip is
// looped to that length with timestamps that keep counting, and every frame is
// handed to the segmenter at its own time on the wall clock. The files then
// appear as they would during a recording: the playlist without ENDLIST first,
// two more lines after each segment, ENDLIST at the end. Serve the folder and
// open the playlist while it runs:
//
//   ./build-cmaf/mp4_segment clip.h264 build-cmaf/live 2000 500 60 &
//   web/hls.html?url=/build-cmaf/live/index.m3u8        (or the same URL in Safari)
//
// What is simulated: the source (a file, with perfectly even frame times) and
// who updates the playlist (this tool; in Push AV the SERVER appends the lines
// from each upload's X-EXTINF-duration header).
//
//   ./build-cmaf/cmaf_check <session_dir>/video/video.init <session_dir>/video/segment_*.m4s
//   ./build-cmaf/hls_dump <session_dir>/video/index.m3u8
//   web/hls.html?url=/<session_dir>/index.m3u8
//   ./build-cmaf/dash_dump <session_dir>/index.mpd
//   web/dash.html?url=/<session_dir>/index.mpd       web/dashjs.html?url=/<session_dir>/index.mpd

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>

#include "dash/mpd_writer.h"
#include "hls/playlist_writer.h"
#include "mp4/avc.h"
#include "mp4/init_segment.h"
#include "mp4/segmenter.h"

using namespace wr;

namespace {

bool write_file(const std::string& path, const uint8_t* data, size_t size) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(data, 1, size, f) == size;
  return std::fclose(f) == 0 && ok;
}

// Replace a file in one step (write beside it, then rename), so a player that
// fetches the playlist while it is being updated never reads half of it.
bool replace_file(const std::string& path, const std::string& text) {
  const std::string temporary = path + ".tmp";
  return write_file(temporary, reinterpret_cast<const uint8_t*>(text.data()), text.size()) &&
         std::rename(temporary.c_str(), path.c_str()) == 0;
}

// Only measures: the bitrate of the busiest segment, for the multivariant playlist.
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
    if (mpd) mpd->add_segment(s.start, s.duration);
    // Live: the playlist a viewer is served gains this segment now (no ENDLIST yet).
    if (!live_playlist.empty() && !replace_file(live_playlist, playlist.growing())) failed = true;
    std::printf("video/%-18s %7zu bytes  %3" PRIu32 " frames  %2" PRIu32 " chunk(s)  first bytes after %.3f s   X-EXTINF-duration: %s\n",
                name_.c_str(), s.bytes, s.frames, s.chunks, first_bytes_at_ - start,
                hls::format_duration(s.duration, timescale_).c_str());
    char row[200];
    std::snprintf(row, sizeof row, "%s    {\"file\": \"%s\", \"start\": %.6f, \"duration\": %.6f, \"keyframe\": true}",
                  json.empty() ? "" : ",\n", name_.c_str(), start, length);
    json += row;
    total_bytes += s.bytes;
    chunks += s.chunks;
  }

  hls::MediaPlaylistWriter playlist;
  dash::MpdWriter* mpd = nullptr;  // the DASH description of the same segments
  std::string live_playlist;  // path of the media playlist to keep up to date; empty = not live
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

}  // namespace

int main(int argc, char** argv) {
  // Positional arguments, and --fps N anywhere after the input file.
  std::vector<const char*> args;
  double fps = 0;  // 0: from the SPS
  bool fps_bad = false;
  for (int i = 1; i < argc; i++) {
    if (std::string(argv[i]) == "--fps") {
      fps = i + 1 < argc ? std::atof(argv[++i]) : 0;
      fps_bad = fps <= 0 || fps > 1000;
    } else {
      args.push_back(argv[i]);
    }
  }
  if (args.size() < 2 || args.size() > 5 || fps_bad) {
    std::fprintf(stderr, "usage: mp4_segment <in.h264> <session_dir> [segment_ms] [chunk_ms] [live_seconds] [--fps N]\n");
    return 2;
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // a line at a time, also into a pipe: live progress stays visible
  const char* in_path = args[0];
  const std::string dir = args[1];
  mp4::SegmenterConfig sc;
  if (args.size() > 2) sc.segment_ms = uint32_t(std::atoi(args[2]));
  if (args.size() > 3) sc.chunk_ms = uint32_t(std::atoi(args[3]));
  const double live_seconds = args.size() > 4 ? std::atof(args[4]) : 0;
  const bool live = live_seconds > 0;
  std::string error;
  if (!mp4::Segmenter::validate(sc, &error)) {
    std::fprintf(stderr, "bad arguments: %s\n", error.c_str());
    return 2;
  }
  std::vector<uint8_t> in;
  if (std::FILE* f = std::fopen(in_path, "rb")) {
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) in.insert(in.end(), buf, buf + n);
    std::fclose(f);
  } else {
    std::fprintf(stderr, "cannot open %s\n", in_path);
    return 1;
  }

  // Frames: runs of NAL units ending with a slice (one slice per frame; see mp4_mux).
  struct Span {
    const uint8_t* begin;
    const uint8_t* end;
  };
  std::vector<Span> frames;
  const uint8_t* begin = nullptr;
  std::optional<h264::Sps> sps;  // the first one: picture size and frame rate
  for (const mp4::Nal& n : mp4::split_annex_b(in.data(), in.size())) {
    if (!sps && error.empty() && n.type() == 7) {
      sps = mp4::read_sps(Bytes(n.data, n.data + n.size), &error);
      if (!sps && error.empty()) error = "unreadable";
    }
    if (!begin) begin = n.data - 3;
    if (n.type() == 1 || n.type() == 5) {
      frames.push_back({begin, n.data + n.size});
      begin = nullptr;
    }
  }
  if (frames.empty()) {
    std::fprintf(stderr, "%s: no H.264 picture found\n", in_path);
    return 1;
  }
  if (!sps) {
    std::fprintf(stderr, "%s: no usable SPS%s%s\n", in_path, error.empty() ? "" : ": ", error.c_str());
    return 1;
  }
  if (fps == 0) fps = sps->frame_rate();
  if (fps <= 0 || fps > 1000) {
    std::fprintf(stderr, "the SPS states no frame rate: give one with --fps\n");
    return 2;
  }
  const int width = sps->width(), height = sps->height();

  mp4::VideoTrackConfig config;  // the picture size comes from the SPS
  sc.timescale = config.timescale;
  sc.first_segment = 1001;  // this tool writes a Matter Push AV session: segment_1001.m4s first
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
  pc.type = pc.final_type = hls::PlaylistType::event;  // what the current Matter spec asks for
  FileSink sink(track_dir, config.timescale, pc);
  if (live) sink.live_playlist = track_dir + "/index.m3u8";
  std::optional<dash::MpdWriter> mpd;  // made at the first frame, when the codec is known
  const auto unix_ms = [] {
    return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  };
  mp4::Segmenter segmenter(sc, sink);
  std::string codec;
  size_t media = 0;
  // Live: loop the clip to the asked length. Frame i is frame (i mod n) of the file, but its
  // TIME keeps counting, so tfdt and the timeline continue as in one long recording.
  const size_t total = live ? size_t(live_seconds * fps + 0.5) : frames.size();
  const auto wall_start = std::chrono::steady_clock::now();

  // The bitrate for the multivariant playlist, which is written FIRST (upload 1). A camera
  // takes the encoder's configured bitrate; a file has none, so one pass over the clip measures it.
  RateSink rate;
  rate.timescale = config.timescale;
  {
    mp4::Segmenter measure(sc, rate);
    for (size_t i = 0; i < frames.size(); i++) {
      Bytes sample;
      mp4::FrameNals found;
      mp4::annex_b_to_sample(frames[i].begin, size_t(frames[i].end - frames[i].begin), sample, &found);
      if (!measure.push(sample.data(), sample.size(), time_of(i), found.keyframe, &error)) break;
    }
    measure.finish(time_of(frames.size()), &error);
  }

  for (size_t i = 0; i < total; i++) {
    const Span& frame = frames[i % frames.size()];
    Bytes sample;
    mp4::FrameNals found;
    mp4::annex_b_to_sample(frame.begin, size_t(frame.end - frame.begin), sample, &found);
    if (live)  // a camera delivers frame i at its capture time: wait for it
      std::this_thread::sleep_until(wall_start + std::chrono::microseconds(int64_t(double(i) * 1e6 / fps)));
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
      // Upload 1: the multivariant playlist.
      hls::VariantStream variant;
      variant.uri = "video/index.m3u8";
      variant.bandwidth = uint32_t(rate.peak + 0.5);
      variant.codecs = codec;
      variant.width = uint32_t(width);
      variant.height = uint32_t(height);
      variant.frame_rate_milli = uint32_t(fps * 1000 + 0.5);
      std::string multivariant;
      if (!hls::write_multivariant_playlist({variant}, multivariant, &error) || !replace_file(dir + "/index.m3u8", multivariant)) {
        std::fprintf(stderr, "multivariant playlist: %s\n", error.c_str());
        return 1;
      }
      // Upload 2: the initial media playlist — EVENT, no segments yet.
      // (The same file is written again at the end, complete: upload 5.) Upload 3: the init segment.
      std::string initial = sink.playlist.initial();
      if (!write_file(track_dir + "/video.init", init.data(), init.size()) || !replace_file(track_dir + "/index.m3u8", initial)) {
        std::fprintf(stderr, "cannot write into %s\n", track_dir.c_str());
        return 1;
      }
      std::printf("SegmentDuration %" PRIu32 " ms, ChunkDuration %" PRIu32 " ms%s\n", sc.segment_ms, sc.chunk_ms,
                  live ? " — LIVE replay: the files appear at the pace of a recording" : "");
      std::printf("%-24s %7zu bytes  the multivariant playlist\n", "index.m3u8", multivariant.size());

      // The DASH manifest of the same segments. Live: a DYNAMIC manifest now, with one nominal
      // duration, which a player turns into segment numbers from the wall clock — no manifest
      // updates are needed while recording. At the end it is replaced by a STATIC one.
      dash::MpdConfig mc;
      mc.codecs = codec;
      mc.bandwidth = variant.bandwidth;
      mc.width = uint32_t(width);
      mc.height = uint32_t(height);
      mc.frame_rate_milli = variant.frame_rate_milli;
      mc.initialization = "video/video.init";
      mc.media = "video/segment_$Number$.m4s";
      mc.timescale = config.timescale;
      mc.start_number = sc.first_segment;
      mc.presentation_time_offset = time_of(0);
      mc.nominal_duration = uint64_t(sc.segment_ms) * config.timescale / 1000;
      // availabilityStartTime: segment k counts as available at AST + k × D. Segments end at
      // keyframes, up to one keyframe interval after their grid point, so AST is set one segment
      // after the first frame's wall-clock time: a player never asks for a segment that is not
      // written yet, at the price of one segment more latency.
      mc.availability_start_ms = unix_ms() + sc.segment_ms;
      mc.minimum_update_period_ms = sc.segment_ms;  // players refetch, and so see the final static manifest
      // The true time, for a player whose clock differs from ours: the Date header of the
      // server's answer to a HEAD request for this very manifest (a relative URL is allowed).
      mc.utc_timing_scheme = "urn:mpeg:dash:utc:http-head:2014";
      mc.utc_timing_value = "index.mpd";
      mpd.emplace(mc);
      sink.mpd = &*mpd;
      if (live) {
        std::string dynamic_mpd;
        if (!mpd->write(dash::MpdType::dynamic_presentation, dash::SegmentTiming::nominal_duration, unix_ms(), dynamic_mpd, &error) ||
            !replace_file(dir + "/index.mpd", dynamic_mpd)) {
          std::fprintf(stderr, "DASH manifest: %s\n", error.c_str());
          return 1;
        }
        std::printf("%-24s %7zu bytes  the DASH manifest: dynamic, availabilityStartTime %s\n", "index.mpd", dynamic_mpd.size(),
                    dash::format_date_time(mc.availability_start_ms).c_str());
      }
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
  sink.set_time(double(time_of(total)) / config.timescale);
  if (!segmenter.finish(time_of(total), &error) || sink.failed) {
    std::fprintf(stderr, "%s\n", sink.failed ? "cannot write a segment file" : error.c_str());
    return 1;
  }

  std::string json = "{\n  \"mime\": \"video/mp4; codecs=\\\"" + codec + "\\\"\",\n  \"init\": \"video.init\",\n  \"segments\": [\n" +
                     sink.json + "\n  ]\n}\n";
  write_file(track_dir + "/pieces.json", reinterpret_cast<const uint8_t*>(json.data()), json.size());

  // Upload 5: the media playlist again, now with every segment and ENDLIST.
  std::string final_playlist = sink.playlist.final();
  replace_file(track_dir + "/index.m3u8", final_playlist);
  // The live manifest gave one nominal duration; it was right only while every segment started
  // in its own slot of the grid. (The final manifest below uses a timeline and is always right.)
  if (live && segmenter.slots_skipped() > 0)
    std::printf("WARNING: %" PRIu64 " grid slot(s) were skipped (a missing keyframe, or a keyframe interval longer than "
                "SegmentDuration): while live, the dynamic DASH manifest pointed players at the wrong segments\n",
                segmenter.slots_skipped());

  // The DASH manifest, final form: static, every segment's real start and duration.
  std::string static_mpd;
  if (!mpd || !mpd->write(dash::MpdType::static_presentation, dash::SegmentTiming::timeline, unix_ms(), static_mpd, &error) ||
      !replace_file(dir + "/index.mpd", static_mpd)) {
    std::fprintf(stderr, "DASH manifest: %s\n", error.c_str());
    return 1;
  }
  std::printf("%-24s %7zu bytes  the DASH manifest: static, a SegmentTimeline of %zu segments\n", "index.mpd", static_mpd.size(),
              mpd->segments());
  std::printf("video/%-18s %7zu bytes  the final media playlist: %zu segments, ENDLIST%s\n", "index.m3u8", final_playlist.size(),
              sink.playlist.segments(), sink.playlist.target_exceeded() ? "  (a segment exceeded the target duration!)" : "");
  std::printf("%zu frames, %zu bytes of video; boxes in the segments %zu bytes (%.2f %%), %" PRIu32 " chunks\n", total,
              media, sink.total_bytes - media, 100.0 * double(sink.total_bytes - media) / double(sink.total_bytes), sink.chunks);
  std::printf("most video held at once: %zu bytes (%.1f %% of the recording)\n", segmenter.peak_buffered(),
              100.0 * double(segmenter.peak_buffered()) / double(media));
  return 0;
}
