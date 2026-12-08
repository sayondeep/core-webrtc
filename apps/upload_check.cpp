// upload_check — Step C1.20a: the product upload path on a real socket: a clip
// played as a camera → IngestSession → Uploader → SocketDriver → the network.
// Every event the uploader reports is printed, with the time.
//
//   ./build-cmaf/upload_check <in.h264> <url> [--interface cmaf|dash|hls] [--segment-ms N]
//                             [--chunk-ms N] [--seconds S] [--ca root.pem] [--cert chain.pem
//                             --key key.pem] [--name host] [--budget BYTES] [--connect-timeout MS]
//
//   url: https://host:port/publishing/point/ (http:// for h2c). The clip loops until --seconds.
// Use it to watch an outage: stop the receiver mid-way and start it again.
// Tooling, not product (C1.20b's pushav is the product's own program).

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/loop.h"
#include "ingest/ingest.h"
#include "ingest_tool.h"
#include "tls_tool.h"
#include "upload/socket_driver.h"
#include "upload/uploader.h"

using namespace wr;

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  if (argc < 3) {
    std::fprintf(stderr, "usage: upload_check <in.h264> <url> [--interface cmaf|dash|hls] [--segment-ms N] [--chunk-ms N]\n"
                         "       [--seconds S] [--ca root.pem] [--cert chain.pem --key key.pem] [--name host]\n"
                         "       [--budget BYTES] [--connect-timeout MS]\n");
    return 2;
  }
  const std::string input = argv[1], url = argv[2];
  std::string interface = "cmaf", ca, cert, key, name;
  uint32_t segment_ms = 2000, chunk_ms = 0;
  double seconds = 0;
  upload::UploaderConfig config;
  std::string error;
  if (!upload::parse_url(url, &config.endpoint, &error)) return std::fprintf(stderr, "%s: %s\n", url.c_str(), error.c_str()), 2;
  for (int i = 3; i < argc; i++) {
    std::string a = argv[i];
    auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--interface") interface = value();
    else if (a == "--segment-ms") segment_ms = uint32_t(std::atoi(value().c_str()));
    else if (a == "--chunk-ms") chunk_ms = uint32_t(std::atoi(value().c_str()));
    else if (a == "--seconds") seconds = std::atof(value().c_str());
    else if (a == "--ca") ca = value();
    else if (a == "--cert") cert = value();
    else if (a == "--key") key = value();
    else if (a == "--name") name = value();
    else if (a == "--budget") config.resend_budget = size_t(std::atol(value().c_str()));
    else if (a == "--connect-timeout") config.connect_timeout_ms = std::atol(value().c_str());
    else return std::fprintf(stderr, "unknown option %s\n", a.c_str()), 2;
  }
  if (config.endpoint.tls && !tool::load_pem(config.tls, ca, cert, key)) return 1;
  if (!name.empty()) config.tls.server_name = name;

  tool::Clip clip;
  if (!tool::read_clip(input, 0, false, clip, &error)) return std::fprintf(stderr, "%s\n", error.c_str()), 1;
  const size_t total = seconds > 0 ? size_t(seconds * clip.fps) : clip.frames.size();

  EventLoop loop;
  const int64_t t0 = EventLoop::now_ms();
  auto at = [&] { return double(EventLoop::now_ms() - t0) / 1000.0; };
  upload::UploaderEvents ev;
  ev.on_state = [&](upload::State s, const std::string& why) {
    std::printf("%7.3f s  %s%s%s\n", at(), upload::state_name(s), why.empty() ? "" : ": ", why.c_str());
  };
  ev.on_answer = [&](const std::string& path, int status, int attempt) {
    std::printf("%7.3f s    %d %s%s\n", at(), status, path.c_str(), attempt > 1 ? (" (attempt " + std::to_string(attempt) + ")").c_str() : "");
  };
  ev.on_lost = [&](const std::string& path, const std::string& why) { std::printf("%7.3f s  LOST %s: %s\n", at(), path.c_str(), why.c_str()); };
  ev.on_failed = [&](const std::string& why) { std::printf("%7.3f s  FAILED: %s\n", at(), why.c_str()); };
  upload::Uploader up(config, ev);
  upload::SocketDriver driver(loop, up);

  ingest::IngestConfig ic;
  ic.interface = interface == "dash" ? ingest::Interface::dash : interface == "hls" ? ingest::Interface::hls : ingest::Interface::cmaf;
  ic.segments.segment_ms = segment_ms;
  ic.segments.chunk_ms = chunk_ms;
  ingest::TrackConfig track;
  track.id = "video";
  track.video.sps = clip.sps;
  track.video.pps = clip.pps;
  track.frame_rate_milli = uint32_t(clip.fps * 1000 + 0.5);
  track.bandwidth = 4000000;
  ingest::IngestSession session(ic, up);
  if (!session.add_track(track, &error)) return std::fprintf(stderr, "%s\n", error.c_str()), 1;
  const auto time_of = [&](size_t i) { return uint64_t(double(i) * 90000 / clip.fps + 0.5); };
  if (!session.start(0, tool::unix_ms(), &error)) return std::fprintf(stderr, "%s\n", error.c_str()), 1;
  std::printf("%zu frames at %.2f fps (%.1f s), %s, %u ms segments, to %s\n", total, clip.fps, double(total) / clip.fps,
              interface.c_str(), segment_ms, url.c_str());

  size_t frame = 0;
  bool ok = true;
  std::function<void()> next_frame = [&] {
    if (up.state() == upload::State::failed) ok = false;
    if (ok && frame < total) {
      const auto& f = clip.frames[frame % clip.frames.size()];
      if (!session.push(0, f.sample.data(), f.sample.size(), time_of(frame), f.keyframe, tool::unix_ms(), &error)) {
        std::printf("%7.3f s  session stopped: %s\n", at(), error.c_str());
        ok = false;
      }
      frame++;
      driver.poke();
      loop.add_timer(std::max<int64_t>(0, t0 + int64_t(double(frame) * 1000 / clip.fps) - EventLoop::now_ms()), next_frame);
      return;
    }
    if (ok) session.finish(time_of(total), tool::unix_ms(), &error);
    driver.poke();
    // Wait until everything is answered (or the upload failed), then stop.
    std::function<void()> wait = [&] {
      if (up.idle() || up.state() == upload::State::failed) {
        std::printf("%7.3f s  done: %" PRIu64 " uploads by the session, %" PRIu64 " lost, %" PRIu64 " connection(s), %s\n", at(),
                    session.uploads(), up.lost(), up.connections(), upload::state_name(up.state()));
        loop.stop();
        return;
      }
      loop.add_timer(50, wait);
    };
    wait();
  };
  next_frame();
  loop.run();
  return ok && up.state() != upload::State::failed && up.lost() == 0 ? 0 : 1;
}
