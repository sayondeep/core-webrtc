// Step C1.20a — the uploader (src/upload/uploader.h): an ingest session's
// requests over one TLS + HTTP/2 connection to a server in memory (our own TLS
// and HTTP/2 server pieces, with ingest::Receiver deciding). The server can
// be told to answer with errors, or to lose the connection; a fake clock.

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "http2/connection.h"
#include "http2/hpack.h"
#include "http2/message.h"
#include "ingest/ingest.h"
#include "ingest/receiver.h"
#include "test.h"
#include "tls/session.h"
#include "tls_test_ca.h"
#include "upload/uploader.h"

#ifdef ESP_PLATFORM
#include <sys/time.h>

#include <ctime>
#endif

using namespace wr;
using namespace wr::upload;

namespace {

// A receiving entity in memory: TLS (optional) → HTTP/2 → ingest::Receiver → a stored tree.
struct Server {
  ingest::Receiver receiver{ingest::ReceiverConfig{{"/up/"}}};
  std::map<std::string, Bytes> store;
  std::map<std::string, std::vector<int>> answer_first;  // path below /up/ → statuses to answer before the real one
  std::vector<std::string> log;                           // "PUT path 201"
  int open = 0;
  bool manifest_while_open = false;  // a manifest arrived while another request was still unanswered
  bool use_tls;
  std::unique_ptr<tls::Session> tls;
  std::unique_ptr<http2::Connection> h2;
  http2::hpack::Decoder decoder;
  struct Request {
    http2::RequestInfo info;
    std::string type;
    Bytes body;
  };
  std::map<uint32_t, Request> requests;

  explicit Server(bool tls_on = true) : use_tls(tls_on) {}

  void connect() {
    requests.clear();
    open = 0;
    decoder = http2::hpack::Decoder();
    http2::Connection::Events e;
    e.on_headers = [this](uint32_t s, const Bytes& block, bool end) {
      http2::hpack::HeaderList h;
      decoder.decode(block, h);
      Request& r = requests[s];
      http2::check_request(h, &r.info);
      for (const auto& x : h)
        if (x.name == "content-type") r.type = x.value;
      open++;
      if ((r.type == "application/dash+xml" || r.type == "application/vnd.apple.mpegurl") && open > 1) manifest_while_open = true;
      if (end) complete(s);
    };
    e.on_data = [this](uint32_t s, const uint8_t* d, size_t n, bool end) {
      auto it = requests.find(s);
      if (it == requests.end()) return;
      it->second.body.insert(it->second.body.end(), d, d + n);
      if (end) complete(s);
    };
    e.on_rst_stream = [this](uint32_t s, http2::Error) {
      if (requests.erase(s)) open--;
    };
    h2 = std::make_unique<http2::Connection>(http2::Role::server, e);
    h2->start();
    tls.reset();
    if (!use_tls) return;
    tls::Config c;
    c.role = tls::Role::server;
    c.identity = test_ca::server_identity();
    c.alpn = {"h2"};
    tls::Session::Events te;
    te.on_data = [this](const uint8_t* d, size_t n) { h2->receive(d, n); };
    tls = std::make_unique<tls::Session>(c, te);
    tls->start();
  }
  void complete(uint32_t s) {
    Request r = std::move(requests[s]);
    requests.erase(s);
    open--;
    const std::string rel = r.info.path.size() > 4 ? r.info.path.substr(4) : r.info.path;
    int status;
    std::string reason = "stored";
    auto f = answer_first.find(rel);
    if (f != answer_first.end() && !f->second.empty()) {
      status = f->second.front();
      reason = "told to";
      f->second.erase(f->second.begin());
    } else {
      ingest::Verdict v = receiver.handle(r.info.method, r.info.path, r.type, r.body);
      status = v.status;
      reason = v.reason;
      if (v.action == ingest::Verdict::Action::store) store[rel] = r.body;
    }
    log.push_back(r.info.method + " " + rel + " " + std::to_string(status));
    Bytes block;
    http2::hpack::Encoder().encode({{":status", std::to_string(status)}, {"content-type", "text/plain"}}, block);
    h2->send_headers(s, block, false);
    h2->send_data(s, reinterpret_cast<const uint8_t*>(reason.data()), reason.size(), true);
  }
  Bytes take() {
    Bytes out = h2 ? h2->take_output() : Bytes();
    if (tls) {
      if (!out.empty()) tls->write(out.data(), out.size());
      out = tls->take_output();
    }
    return out;
  }
  void give(const Bytes& b) {
    if (tls) tls->receive(b.data(), b.size());
    else if (h2) h2->receive(b.data(), b.size());
  }
};

// The network between the two, and the clock.
struct Net {
  Net(Uploader& u, Server& s) : up(u), server(s) {}
  Uploader& up;
  Server& server;
  int64_t now = 1000;
  bool down = false;  // the server cannot be reached
  void pump() {
    up.tick(now);
    if (up.wants_close()) up.tcp_failed("closed");
    if (up.wants_connection()) {
      if (down) {
        up.tcp_failed("connection refused");  // nobody listens: refused at once
      } else {
        server.connect();
        up.tcp_connected();
      }
    }
    for (int i = 0; i < 400; i++) {
      Bytes a = up.take_output(), b = server.take();
      if (!a.empty()) server.give(a);
      if (!b.empty()) up.receive(b.data(), b.size());
      if (a.empty() && b.empty()) break;
    }
  }
  void advance(int64_t ms) {
    now += ms;
    pump();
  }
  void cut() {  // the connection breaks
    up.tcp_failed("connection reset");
  }
};

UploaderConfig config(bool tls_on = true) {
  UploaderConfig c;
  std::string why;
  parse_url(tls_on ? "https://ingest.test/up/" : "http://ingest.test/up/", &c.endpoint, &why);
  c.tls.trust_roots = {test_ca::root()};
  return c;
}

ingest::TrackConfig track() {
  ingest::TrackConfig t;
  t.id = "video";
  t.video.track_id = 1;
  t.video.sps = from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724");
  t.video.pps = from_hex("68ce3c80");
  t.bandwidth = 2000000;
  t.frame_rate_milli = 30000;
  return t;
}

// What the session uploads, assembled (the stored tree the receiver should end with).
struct Collect : ingest::StreamingUploadSink {
  std::map<std::string, Bytes> tree;
  std::map<uint64_t, std::pair<std::string, Bytes>> open;
  uint64_t next = 1;
  bool upload(ingest::Upload&& u, std::string*) override {
    tree[u.path] = std::move(u.body);
    return true;
  }
  uint64_t begin(ingest::Upload&& h, std::string*) override {
    open[next] = {h.path, {}};
    return next++;
  }
  bool body(uint64_t id, const uint8_t* d, size_t n, std::string*) override {
    open[id].second.insert(open[id].second.end(), d, d + n);
    return true;
  }
  bool end(uint64_t id, std::string*) override {
    tree[open[id].first] = std::move(open[id].second);
    open.erase(id);
    return true;
  }
};

// 30 fps, a keyframe every second, 1 s segments, for `seconds`; `each_frame` runs after every frame.
template <typename F>
bool record(ingest::Interface i, ingest::UploadSink& sink, int seconds, F each_frame, std::string* error) {
  ingest::IngestConfig c;
  c.interface = i;
  c.segments.segment_ms = 1000;
  ingest::IngestSession s(c, sink);
  const int64_t t0 = 1765000000000;
  if (!s.add_track(track(), error) || !s.start(0, t0, error)) return false;
  // One sample: a 4-byte length, then the NAL unit (as IngestSession takes it — not Annex B).
  Bytes frame(400, 0x11);
  frame[0] = 0, frame[1] = 0, frame[2] = 0x01, frame[3] = 0x8C, frame[4] = 0x65, frame[5] = 0x88;  // 396 bytes
  for (int f = 0; f < seconds * 30; f++) {
    if (!s.push(0, frame.data(), frame.size(), uint64_t(f) * 3000, f % 30 == 0, t0 + f * 33, error)) return false;
    each_frame(f);
  }
  return s.finish(uint64_t(seconds) * 90000, t0 + seconds * 1000, error);
}

void clock_for_tests() {
#ifdef ESP_PLATFORM
  if (std::time(nullptr) < 1577836800) {
    timeval tv{1765180800, 0};
    settimeofday(&tv, nullptr);
  }
#endif
}

}  // namespace

TEST(upload_parse_url_takes_publishing_points_only) {
  Endpoint e;
  std::string why;
  CHECK(parse_url("https://ingest.example.com/cam/1/", &e, &why));
  CHECK(e.tls && e.host == "ingest.example.com" && e.port == 443 && e.path == "/cam/1/");
  CHECK(parse_url("https://127.0.0.1:8443/up/", &e));
  CHECK(e.port == 8443 && e.host == "127.0.0.1");
  CHECK(parse_url("http://localhost:8080/up/", &e) && !e.tls);
  CHECK(!parse_url("https://x.test/up", &e, &why));
  CHECK_EQ(why, "a publishing point ends with '/'");
  CHECK(!parse_url("https://x.test/up/?a=1", &e, &why));
  CHECK(!parse_url("ftp://x.test/", &e));
  CHECK(!parse_url("https://:443/", &e));
  CHECK(!parse_url("https://x.test:99999/", &e));
}

TEST(upload_every_interface_arrives_whole_and_in_order_over_tls) {
  clock_for_tests();
  for (auto i : {ingest::Interface::cmaf, ingest::Interface::dash, ingest::Interface::hls}) {
    Server server;
    std::vector<std::string> states;
    UploaderEvents ev;
    ev.on_state = [&](State s, const std::string&) { states.push_back(state_name(s)); };
    Uploader up(config(), ev);
    Net net(up, server);
    Collect expected;
    std::string error;
    CHECK(record(i, expected, 4, [](int) {}, &error));
    CHECK(record(i, up, 4, [&](int) { net.advance(33); }, &error));
    CHECK_EQ(error, "");
    net.pump();
    CHECK(up.idle());
    CHECK(server.store == expected.tree);
    CHECK(!server.manifest_while_open);  // a manifest never overtook an unanswered request
    CHECK_EQ(up.connections(), uint64_t(1));
    CHECK_EQ(up.kept_bytes(), size_t(0));
    if (!states.empty()) CHECK_EQ(states[0], "connecting");
    if (states.size() > 1) CHECK_EQ(states[1], "connected");
  }
}

TEST(upload_a_lost_connection_resends_what_was_cut_short) {
  clock_for_tests();
  Server server(false);
  std::vector<std::string> states, lost;
  UploaderEvents ev;
  ev.on_state = [&](State s, const std::string&) { states.push_back(state_name(s)); };
  ev.on_lost = [&](const std::string& p, const std::string&) { lost.push_back(p); };
  Uploader up(config(false), ev);
  Net net(up, server);
  Collect expected;
  std::string error;
  CHECK(record(ingest::Interface::dash, expected, 5, [](int) {}, &error));
  // In the middle of segment 2 the connection breaks; the server stays away 1.5 s.
  CHECK(record(ingest::Interface::dash, up, 5,
               [&](int f) {
                 if (f == 40) net.cut(), net.down = true;
                 if (f == 85) net.down = false;
                 net.advance(33);
               },
               &error));
  CHECK_EQ(error, "");
  for (int k = 0; k < 10 && !up.idle(); k++) net.advance(1000);
  CHECK(up.idle());
  CHECK(lost.empty());
  CHECK(server.store == expected.tree);
  CHECK_EQ(up.connections(), uint64_t(2));
  // connected; waiting 1 s; a try refused (still down); waiting 2 s; connected.
  std::string seq;
  for (const auto& s : states) seq += s + " ";
  CHECK_EQ(seq, "connecting connected waiting idle connecting waiting idle connecting connected ");
  // The cut-short segment went again — after its header.
  size_t header_again = 0, seg2 = 0;
  for (size_t k = 0; k < server.log.size(); k++) {
    if (server.log[k] == "PUT video/init.cmfv 200") header_again = k;
    if (server.log[k] == "PUT video/segment-2.cmfv 201") seg2 = k;
  }
  CHECK(header_again > 0 && seg2 > header_again);
}

TEST(upload_error_answers_resend_the_header_then_the_segment) {
  clock_for_tests();
  Server server(false);
  server.answer_first["video/segment-2.cmfv"] = {503, 412};
  std::vector<std::string> answers;
  UploaderEvents ev;
  ev.on_answer = [&](const std::string& p, int s, int attempt) {
    answers.push_back(p + " " + std::to_string(s) + " #" + std::to_string(attempt));
  };
  Uploader up(config(false), ev);
  Net net(up, server);
  Collect expected;
  std::string error;
  CHECK(record(ingest::Interface::cmaf, expected, 4, [](int) {}, &error));
  CHECK(record(ingest::Interface::cmaf, up, 4, [&](int) { net.advance(33); }, &error));
  net.pump();
  CHECK(up.idle());
  CHECK(server.store == expected.tree);
  // 503, header again, 412, header again, then the segment — its third attempt.
  std::string seq;
  for (const auto& a : answers)
    if (a.find("segment-2") != std::string::npos || a.find("init") != std::string::npos) seq += a + " | ";
  CHECK_EQ(seq, "video/init.cmfv 201 #1 | video/segment-2.cmfv 503 #1 | video/init.cmfv 200 #1 | "
                "video/segment-2.cmfv 412 #2 | video/init.cmfv 200 #1 | video/segment-2.cmfv 201 #3 | ");
}

TEST(upload_settings_errors_stop_the_recording) {
  clock_for_tests();
  // 403 twice (resent once, as DASH-IF allows): failed, with the server's reason.
  {
    Server server(false);
    server.answer_first["video/segment-1.cmfv"] = {403, 403};
    std::string failed;
    UploaderEvents ev;
    ev.on_failed = [&](const std::string& why) { failed = why; };
    Uploader up(config(false), ev);
    Net net(up, server);
    std::string error;
    record(ingest::Interface::cmaf, up, 3, [&](int) { net.advance(33); }, &error);
    CHECK(up.state() == State::failed);
    CHECK_EQ(failed, "video/segment-1.cmfv: 403 told to");
    CHECK(error.find("the upload has failed") != std::string::npos);  // the session learned it at its next upload
  }
  // 404: no publishing point — at once.
  {
    Server server(false);
    server.answer_first["manifest.mpd"] = {404};
    Uploader up(config(false), {});
    Net net(up, server);
    std::string error;
    record(ingest::Interface::cmaf, up, 2, [&](int) { net.advance(33); }, &error);
    CHECK(up.state() == State::failed);
  }
  // The server's certificate is not trusted: a setting, not an outage — no retrying.
  {
    Server server(true);
    UploaderConfig c = config();
    c.tls.trust_roots = {test_ca::intermediate()};
    std::string failed;
    UploaderEvents ev;
    ev.on_failed = [&](const std::string& why) { failed = why; };
    Uploader up(c, ev);
    Net net(up, server);
    std::string error;
    record(ingest::Interface::cmaf, up, 1, [&](int) { net.advance(33); }, &error);
    CHECK(up.state() == State::failed);
    CHECK(failed.find("TLS: the server's certificate") == 0);
    CHECK_EQ(up.connections(), uint64_t(1));
  }
}

TEST(upload_a_long_outage_loses_segments_and_goes_on_at_the_live_edge) {
  clock_for_tests();
  Server server(false);
  std::vector<std::string> lost;
  UploaderEvents ev;
  ev.on_lost = [&](const std::string& p, const std::string&) { lost.push_back(p); };
  UploaderConfig c = config(false);
  c.resend_budget = 30000;  // about 2.5 segments of these 12 KB ones
  Uploader up(c, ev);
  Net net(up, server);
  std::string error;
  // Down from 1.2 s to 7.5 s: six segments made while nobody listens.
  CHECK(record(ingest::Interface::cmaf, up, 10,
               [&](int f) {
                 if (f == 36) net.cut(), net.down = true;
                 if (f == 225) net.down = false;
                 net.advance(33);
                 CHECK(up.kept_bytes() <= c.resend_budget + 1000);  // the budget holds (manifests may exceed it)
               },
               &error));
  CHECK_EQ(error, "");
  for (int k = 0; k < 40 && !up.idle(); k++) net.advance(1000);
  CHECK(up.idle());
  CHECK(!lost.empty());
  CHECK(up.lost() == lost.size());
  // The oldest went; the newest arrived: the live edge.
  CHECK(server.store.count("video/segment-10.cmfv") == 1);
  CHECK(server.store.count("video/segment-2.cmfv") == 0);
  for (const auto& p : lost) CHECK(server.store.count(p) == 0);
}

TEST(upload_a_connect_that_takes_too_long_is_given_up) {
  clock_for_tests();
  Server server(false);
  std::vector<std::string> why;
  UploaderEvents ev;
  ev.on_state = [&](State s, const std::string& w) { why.push_back(std::string(state_name(s)) + (w.empty() ? "" : ": " + w)); };
  Uploader up(config(false), ev);
  ingest::Upload u;
  u.path = "manifest.mpd";
  u.content_type = "application/dash+xml";
  u.body = Bytes{'<', 'M', 'P', 'D', '/', '>'};
  up.set_time(0);
  CHECK(up.upload(std::move(u), nullptr));
  CHECK(up.wants_connection());  // the driver starts a connect ... that never completes
  up.tick(3999);
  CHECK(up.state() == State::connecting);
  up.tick(4000);
  CHECK(up.state() == State::waiting);
  CHECK(why.size() >= 2 && why[1] == "waiting: no connection within 4000 ms — again in 1000 ms");
  CHECK_EQ(up.next_deadline(), 5000);
}
