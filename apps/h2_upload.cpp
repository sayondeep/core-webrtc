// h2_upload — Step C1.18b: uploads over HTTP/2 (h2c, prior knowledge) with our
// own client. Two modes:
//
//   ./build-cmaf/h2_upload replay <out_dir> <ip> <port> [--prefix /p/] [--parallel]
//       every request of a cmaf_ingest / matter_push_av folder (uploads.txt) —
//       the HTTP/2 counterpart of ingest_push.sh. In order, each after the
//       previous one was answered: the upload order is a rule (DASH-IF "segment,
//       then playlist"; Matter "tracks start after the manifest completed"), so it
//       stops at the first refusal, as ingest_push.sh does.
//       --parallel: all at once, as far as the server's stream limit allows —
//       HTTP/2's multiplexing, but the answers then come in any order
//
//   ./build-cmaf/h2_upload live <in.h264> <ip> <port> [--interface cmaf|dash]
//                         [--segment-ms N] [--chunk-ms N] [--cancel-at S] [--prefix /p/]
//       the clip played as a camera, in real time; each segment's request starts
//       with the segment and its chunks leave as the segmenter makes them
//       (StreamingUploadSink). Every chunk is logged with the time it left and
//       the capture time of its last frame: the delay is one chunk, not one
//       segment. --cancel-at S cancels the segment being sent at S seconds
//       (RST_STREAM CANCEL) and stops.
//
// TLS (C1.19a), for both modes:
//   --tls --ca root.pem [--cert chain.pem --key key.pem] [--name host]
//       TLS 1.3 with ALPN h2: the server checked against the roots in --ca and
//       the name --name (default: the address); our certificate (then its
//       intermediates) and key when given. Without --tls: h2c, prior knowledge.
//   --psa-key ID --psa-dir DIR  (C1.19b) instead of --key: a persistent PSA key
//       made by tls_device — it signs inside PSA, it is never read out.
//
// Tooling, not product.

#include <unistd.h>

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "core/loop.h"
#include "core/socket.h"
#include "core/tcp.h"
#include "http2/client.h"
#include "ingest/ingest.h"
#include "ingest_tool.h"
#include "tls/keys.h"
#include "tls_tool.h"

using namespace wr;
using namespace wr::http2;

namespace {

int64_t t0 = 0;
double since_start() { return double(EventLoop::now_ms() - t0) / 1000.0; }

// The client on a TCP connection — through a TLS session when one is given — driven
// by the loop. HTTP/2 bytes go into TLS, TLS records onto TCP, and back.
struct Link {
  EventLoop& loop;
  TcpConnection tcp;
  Client client;
  std::string authority;
  std::unique_ptr<tls::Session> tls;
  Link(EventLoop& l, TcpConnection t, Client::Events ev, const std::string& auth)
      : loop(l), tcp(std::move(t)), client(std::move(ev), 256 * 1024), authority(auth) {}
  void flush() {
    Bytes out = client.take_output();
    if (tls) {
      if (!out.empty()) tls->write(out.data(), out.size());
      out = tls->take_output();
    }
    if (!out.empty()) tcp.send(out.data(), out.size());
    while (tcp.has_pending() && tcp.flush()) {
    }
  }
  void received(const uint8_t* data, size_t size) {
    if (tls) tls->receive(data, size);  // the plaintext reaches client.receive() through on_data
    else client.receive(data, size);
  }
  void watch(std::function<void()> on_closed) {
    loop.watch_readable(tcp.fd(), [this, on_closed] {
      uint8_t buf[16384];
      for (;;) {
        long n = tcp.recv(buf, sizeof buf);
        if (n == TcpConnection::kWouldBlock) break;
        if (n <= 0) {
          loop.unwatch(tcp.fd());
          on_closed();
          return;
        }
        received(buf, size_t(n));
        flush();
      }
    });
  }
  hpack::HeaderList headers(const std::string& method, const std::string& path, const std::string& type,
                            const std::vector<std::pair<std::string, std::string>>& extra = {}) const {
    hpack::HeaderList h = {{":method", method}, {":scheme", tls ? "https" : "http"}, {":authority", authority}, {":path", path}};
    if (!type.empty()) h.push_back({"content-type", type});
    for (const auto& e : extra) h.push_back({e.first, e.second});
    return h;
  }
};

// The ingest session's sink: whole uploads and streamed segments, both as HTTP/2 requests.
struct H2Sink : ingest::StreamingUploadSink {
  Link& link;
  std::string prefix;
  std::map<uint64_t, std::pair<std::string, size_t>> open;  // stream -> path, bytes so far
  double last_capture = 0;                                  // capture time of the newest frame (s)
  explicit H2Sink(Link& l, std::string p) : link(l), prefix(std::move(p)) {}
  bool upload(ingest::Upload&& u, std::string* error) override {
    const uint32_t s = link.client.request(link.headers(u.method == ingest::Method::put ? "PUT" : "POST", prefix + u.path,
                                                        u.content_type, u.headers), false);
    if (!s) return *error = "the connection is closed", false;
    link.client.write(s, u.body.data(), u.body.size());
    link.client.end(s);
    std::printf("%7.3f s  %-32s %8zu bytes, whole\n", since_start(), u.path.c_str(), u.body.size());
    link.flush();
    return true;
  }
  uint64_t begin(ingest::Upload&& head, std::string* error) override {
    const uint32_t s = link.client.request(link.headers(head.method == ingest::Method::put ? "PUT" : "POST", prefix + head.path,
                                                        head.content_type, head.headers), false);
    if (!s) return *error = "the connection is closed", 0;
    open[s] = {head.path, 0};
    std::printf("%7.3f s  %-32s request started (stream %u)\n", since_start(), head.path.c_str(), s);
    link.flush();
    return s;
  }
  bool body(uint64_t id, const uint8_t* data, size_t size, std::string* error) override {
    if (!link.client.write(uint32_t(id), data, size)) return *error = "the request is gone (cancelled or failed)", false;
    open[id].second += size;
    link.flush();
    std::printf("%7.3f s  %-32s +%7zu bytes (last frame captured %.3f s: %3.0f ms ago)%s\n", since_start(), open[id].first.c_str(),
                size, last_capture, (since_start() - last_capture) * 1000, link.client.writable(uint32_t(id)) ? "" : "  [over high water]");
    return true;
  }
  bool end(uint64_t id, std::string*) override {
    link.client.end(uint32_t(id));
    link.flush();
    std::printf("%7.3f s  %-32s ended, %zu bytes\n", since_start(), open[id].first.c_str(), open[id].second);
    open.erase(id);
    return true;
  }
};

int usage() {
  std::fprintf(stderr,
               "usage: h2_upload replay <out_dir> <ip> <port> [--prefix /p/] [--parallel]\n"
               "       h2_upload live <in.h264> <ip> <port> [--interface cmaf|dash] [--segment-ms N] [--chunk-ms N]\n"
               "                      [--cancel-at S] [--prefix /p/]\n"
               "       TLS (either mode): --tls --ca root.pem [--cert chain.pem --key key.pem] [--name host]\n"
               "                          [--psa-key ID --psa-dir DIR]  (instead of --key: tls_device's key)\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  if (argc < 5) return usage();
  const std::string mode = argv[1], input = argv[2], ip = argv[3];
  const uint16_t port = uint16_t(std::atoi(argv[4]));
  std::string prefix = "/", interface = "cmaf";
  uint32_t segment_ms = 2000, chunk_ms = 500;
  double cancel_at = -1;
  bool parallel = false, use_tls = false;
  std::string ca, cert, key, name, psa_dir;
  uint32_t psa_key = 0;
  for (int i = 5; i < argc; i++) {
    std::string a = argv[i];
    auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--prefix") prefix = value();
    else if (a == "--interface") interface = value();
    else if (a == "--segment-ms") segment_ms = uint32_t(std::atoi(value().c_str()));
    else if (a == "--chunk-ms") chunk_ms = uint32_t(std::atoi(value().c_str()));
    else if (a == "--cancel-at") cancel_at = std::atof(value().c_str());
    else if (a == "--parallel") parallel = true;
    else if (a == "--tls") use_tls = true;
    else if (a == "--ca") ca = value();
    else if (a == "--cert") cert = value();
    else if (a == "--key") key = value();
    else if (a == "--name") name = value();
    else if (a == "--psa-key") psa_key = uint32_t(std::strtoul(value().c_str(), nullptr, 0));
    else if (a == "--psa-dir") psa_dir = value();
    else return usage();
  }
  if (prefix.empty() || prefix.back() != '/') prefix += "/";
  auto addr = SocketAddr::from_ipv4(ip, port);
  auto tcp = addr ? TcpConnection::connect(*addr) : std::nullopt;
  if (!tcp) {
    std::fprintf(stderr, "cannot connect to %s:%u\n", ip.c_str(), port);
    return 1;
  }

  EventLoop loop;
  t0 = EventLoop::now_ms();
  size_t answered = 0, failed = 0, sent = 0;
  bool producing = true;
  Client::Events ev;
  ev.on_response = [&](uint32_t s, int status, const hpack::HeaderList&) {
    std::printf("%7.3f s  stream %u: %d\n", since_start(), s, status);
    answered++;
    if (status >= 300) failed++;
  };
  ev.on_failed = [&](uint32_t s, Error e, bool retry, const std::string& why) {
    std::printf("%7.3f s  stream %u FAILED: %s (%s)%s\n", since_start(), s, error_name(e), why.c_str(), retry ? ", safe to retry" : "");
    failed++;
    answered++;
  };
  Link link(loop, std::move(*tcp), ev, (name.empty() ? ip : name) + ":" + std::to_string(port));
  if (use_tls) {
    tls::Config c;
    c.role = tls::Role::client;
    c.server_name = name.empty() ? ip : name;
    c.alpn = {"h2"};
    if (!tool::load_pem(c, ca, psa_key ? "" : cert, psa_key ? "" : key)) return 1;
    if (psa_key) {
      // PSA reads persistent keys from files in the current folder: load it there, once.
      char here[1024];
      if (!getcwd(here, sizeof here) || chdir(psa_dir.empty() ? "." : psa_dir.c_str()) != 0) return 1;
      const bool found = tls::key_exists(psa_key);
      if (chdir(here) != 0 || !found) return std::fprintf(stderr, "no PSA key %u in %s\n", psa_key, psa_dir.c_str()), 1;
      auto chain = tls::certificates_from_pem(tool::read_text(cert));
      if (chain.empty()) return std::fprintf(stderr, "--psa-key needs --cert\n"), 1;
      tls::Identity id;
      id.certificate = chain[0];
      id.intermediates.assign(chain.begin() + 1, chain.end());
      id.key.psa_key_id = psa_key;
      c.identity = std::move(id);
    }
    tls::Session::Events te;
    te.on_connected = [&](const tls::Peer& p) {
      std::printf("%7.3f s  TLS: %s, %s, ALPN %s, server %s, sha-256 %s\n", since_start(), p.version.c_str(), p.cipher_suite.c_str(),
                  p.alpn.c_str(), p.subject.c_str(), tool::hex_fingerprint(p.fingerprint).c_str());
    };
    te.on_data = [&](const uint8_t* d, size_t n) { link.client.receive(d, n); };
    te.on_failed = [&](tls::Failure f, const std::string& why) {
      std::printf("%7.3f s  TLS FAILED (%s): %s\n", since_start(), tls::failure_name(f), why.c_str());
      failed++;
      link.flush();  // our alert, if any
      loop.stop();
    };
    te.on_closed = [&] { std::printf("%7.3f s  TLS: the server closed (close_notify)\n", since_start()); };
    link.tls = std::make_unique<tls::Session>(std::move(c), std::move(te));
    std::string why;
    if (!link.tls->start(&why)) return std::fprintf(stderr, "TLS: %s\n", why.c_str()), 1;
  }
  link.client.start();
  link.flush();
  link.watch([&] {
    std::printf("the server closed the connection\n");
    loop.stop();
  });
  // Poll for "everything answered" — a tool, so simply every 20 ms.
  std::function<void()> check_done = [&] {
    if (!producing && answered >= sent) {
      link.client.close();
      link.flush();
      std::printf("%zu requests, %zu answered, %zu failed\n", sent, answered, failed);
      loop.stop();
      return;
    }
    loop.add_timer(20, check_done);
  };

  if (mode == "replay") {
    std::ifstream list(input + "/uploads.txt");
    if (!list) return std::fprintf(stderr, "%s/uploads.txt not found\n", input.c_str()), 1;
    struct Item {
      std::string method, path, type, body_file;
      std::vector<std::pair<std::string, std::string>> extra;
    };
    auto items = std::make_shared<std::vector<Item>>();
    std::string line;
    while (std::getline(list, line)) {
      std::vector<std::string> f;
      std::stringstream ss(line);
      for (std::string x; std::getline(ss, x, '\t');) f.push_back(x);
      if (f.size() < 5) continue;
      Item it{f[1], f[2], f[3], f[4], {}};
      for (size_t k = 5; k < f.size(); k++) {
        const size_t colon = f[k].find(": ");
        if (colon != std::string::npos) it.extra.push_back({f[k].substr(0, colon), f[k].substr(colon + 2)});
      }
      items->push_back(it);
    }
    size_t next = 0;
    auto send_next = [&]() {
      const Item& it = (*items)[next++];
      std::ifstream b(input + "/" + it.body_file, std::ios::binary);
      Bytes body((std::istreambuf_iterator<char>(b)), std::istreambuf_iterator<char>());
      const uint32_t s = link.client.request(link.headers(it.method, prefix + it.path, it.type, it.extra), false);
      link.client.write(s, body.data(), body.size());
      link.client.end(s);
      sent++;
      std::printf("%7.3f s  stream %u: %s %s, %zu bytes\n", since_start(), s, it.method.c_str(), it.path.c_str(), body.size());
      link.flush();
    };
    // The next request once the previous one is answered (lives as long as the loop runs) —
    // and none after a refusal: what follows would name what the receiver does not have.
    std::function<void()> step = [&] {
      if (failed && next < items->size()) {
        std::printf("stopping after a refused request (%zu of %zu sent)\n", next, items->size());
        next = items->size();
      }
      if (answered == sent && next < items->size()) send_next();
      if (next < items->size()) loop.add_timer(2, step);
    };
    if (parallel) {
      while (next < items->size()) send_next();
    } else if (!items->empty()) {
      send_next();
      loop.add_timer(2, step);
    }
    // Done when everything was sent and answered.
    std::function<void()> wait_all = [&] {
      if (next == items->size()) {
        producing = false;
        check_done();
        return;
      }
      loop.add_timer(5, wait_all);
    };
    wait_all();
    loop.run();
    return failed ? 1 : 0;
  }
  if (mode != "live") return usage();

  // Live: a camera, in real time.
  tool::Clip clip;
  std::string error;
  if (!tool::read_clip(input, 0, false, clip, &error)) return std::fprintf(stderr, "%s\n", error.c_str()), 1;
  ingest::IngestConfig config;
  config.interface = interface == "dash" ? ingest::Interface::dash : ingest::Interface::cmaf;
  config.cmaf_mpd = false;
  config.segments.segment_ms = segment_ms;
  config.segments.chunk_ms = chunk_ms;
  ingest::TrackConfig track;
  track.id = "video";
  track.video.sps = clip.sps;
  track.video.pps = clip.pps;
  track.frame_rate_milli = uint32_t(clip.fps * 1000 + 0.5);
  track.bandwidth = 4000000;
  H2Sink sink(link, prefix);
  ingest::IngestSession session(config, sink);
  if (!session.add_track(track, &error)) return std::fprintf(stderr, "%s\n", error.c_str()), 1;
  std::printf("live: %zu frames at %.2f fps, %u ms segments of %u ms chunks, streaming: %s\n", clip.frames.size(), clip.fps,
              segment_ms, chunk_ms, session.streaming() ? "yes" : "no");
  const auto time_of = [&](size_t i) { return uint64_t(double(i) * 90000 / clip.fps + 0.5); };
  if (!session.start(0, tool::unix_ms(), &error)) return std::fprintf(stderr, "%s\n", error.c_str()), 1;
  size_t frame = 0;
  std::function<void()> next_frame = [&] {
    if (cancel_at >= 0 && since_start() >= cancel_at && !sink.open.empty()) {
      const uint32_t s = uint32_t(sink.open.begin()->first);
      std::printf("%7.3f s  cancelling stream %u (%s) mid-segment\n", since_start(), s, sink.open.begin()->second.first.c_str());
      link.client.cancel(s);
      link.flush();
      producing = false;
      sent = answered;  // nothing more to wait for
      check_done();
      return;
    }
    if (frame < clip.frames.size()) {
      sink.last_capture = double(frame) / clip.fps;
      if (!session.push(0, clip.frames[frame].sample.data(), clip.frames[frame].sample.size(), time_of(frame),
                        clip.frames[frame].keyframe, tool::unix_ms(), &error)) {
        std::printf("session: %s\n", error.c_str());
        producing = false;
        check_done();
        return;
      }
      frame++;
      // The next frame at its capture time.
      const int64_t due = t0 + int64_t(double(frame) * 1000 / clip.fps);
      loop.add_timer(std::max<int64_t>(0, due - EventLoop::now_ms()), next_frame);
      return;
    }
    session.finish(time_of(clip.frames.size()), tool::unix_ms(), &error);
    sent = session.uploads();
    producing = false;
    check_done();
  };
  next_frame();
  loop.run();
  return failed ? 1 : 0;
}
