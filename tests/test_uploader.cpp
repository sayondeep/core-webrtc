// Step C1.20a — the uploader (src/upload/uploader.h): an ingest session's
// requests over one TLS + HTTP/2 connection to a server in memory (our own TLS
// and HTTP/2 server pieces, with ingest::Receiver deciding). The server can
// be told to answer with errors, or to lose the connection; a fake clock.

#include <algorithm>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "dash/mpd.h"
#include "http2/connection.h"
#include "http2/hpack.h"
#include "http2/message.h"
#include "ingest/ingest.h"
#include "ingest/receiver.h"
#include "test.h"
#include "tls/session.h"
#include "tls_test_ca.h"
#include "upload/uploader.h"
#include "upload_test_server.h"

#ifdef ESP_PLATFORM
#include <sys/time.h>

#include <ctime>
#endif

using namespace wr;
using namespace wr::upload;
using wr::test_server::Server;

namespace {

// The network between the two, and the clock.
struct Net {
  Net(Uploader& u, Server& s) : up(u), server(s) {}
  Uploader& up;
  Server& server;
  int64_t now = 1000;
  bool down = false;  // the server cannot be reached
  size_t bytes_per_ms = 0;  // C1.23a: the uplink's rate (0: no limit)
  bool black_hole = false;  // C1.23b: bytes go out and nothing comes back (a frozen server)
  size_t allowance = SIZE_MAX;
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
      Bytes a = up.take_output(allowance), b = black_hole ? Bytes() : server.take();
      if (bytes_per_ms) allowance -= a.size();
      if (black_hole) a.clear();  // taken by TCP, never delivered
      if (!a.empty()) server.give(a);
      if (!b.empty()) up.receive(b.data(), b.size());
      if (a.empty() && b.empty()) break;
    }
  }
  void advance(int64_t ms) {
    now += ms;
    allowance = bytes_per_ms ? bytes_per_ms * size_t(ms) : SIZE_MAX;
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

TEST(upload_a_protocol_may_forbid_resending_the_header) {
  // Matter fixes the upload order: after a 5xx the segment goes again — the header does not; and a
  // 400 is final (the receiver judged it).
  clock_for_tests();
  Server server(false);
  server.answer_first["video/segment-2.cmfv"] = {503};
  std::vector<std::string> answers;
  UploaderEvents ev;
  ev.on_answer = [&](const std::string& p, int s, int) { answers.push_back(p + " " + std::to_string(s)); };
  UploaderConfig c = config(false);
  c.rules = {false, false};
  Uploader up(c, ev);
  Net net(up, server);
  std::string error;
  CHECK(record(ingest::Interface::cmaf, up, 3, [&](int) { net.advance(33); }, &error));
  net.pump();
  int headers = 0;
  for (const auto& a : answers) headers += a.rfind("video/init.cmfv", 0) == 0;
  CHECK_EQ(headers, 1);  // once, at the start
  CHECK(server.store.count("video/segment-2.cmfv") == 1);
  // A 400 under these rules: failed at once, not sent again.
  Server s2(false);
  s2.answer_first["video/segment-1.cmfv"] = {400, 201};
  Uploader up2(c, {});
  Net net2(up2, s2);
  record(ingest::Interface::cmaf, up2, 2, [&](int) { net2.advance(33); }, &error);
  CHECK(up2.state() == State::failed);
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

// C1.23a: a receiver that takes nothing (its HTTP/2 window stays 0). Before, every chunk went into
// HTTP/2 regardless and waited there without limit; now HTTP/2 holds at most the high water per
// stream, the copies at most the budget — and the oldest segments go, in order.
TEST(upload_memory_stays_bounded_when_the_receiver_takes_nothing) {
  clock_for_tests();
  Server server(false);
  server.settings.initial_window_size = 0;
  std::vector<std::string> lost;
  UploaderEvents ev;
  ev.on_lost = [&](const std::string& p, const std::string&) { lost.push_back(p); };
  UploaderConfig c = config(false);
  c.resend_budget = 40000;
  c.high_water = 8192;
  Uploader up(c, ev);
  Net net(up, server);
  std::string error;
  size_t peak = 0;
  record(ingest::Interface::cmaf, up, 10,
         [&](int) {
           net.advance(33);
           peak = std::max(peak, up.memory_bytes());
         },
         &error);
  CHECK(peak <= c.resend_budget + 4 * c.high_water);  // the copies + what may wait in HTTP/2
  CHECK(lost.size() >= 6);                              // ten 12 KB segments, a 40 KB budget
  CHECK(lost.front() == "video/segment-1.cmfv" || lost.front() == "video/segment-2.cmfv");  // the oldest first
  CHECK(server.store.count("video/segment-10.cmfv") == 0);  // nothing got through
}

// C1.23a, from the P4 at 800 kbit/s: a whole segment arrived while another was 90% sent, and both
// did not fit. Making room cut the one nearly done — then let the new one go as well: nothing ever
// arrived. Now the newcomer goes (it cost nothing), the one being sent finishes, and every
// substitute lands where its segment was: the server sees the numbers in order.
TEST(upload_a_slow_link_finishes_the_segment_being_sent) {
  clock_for_tests();
  Server server(false);
  std::vector<std::string> lost, why;
  UploaderEvents ev;
  ev.on_lost = [&](const std::string& p, const std::string& w) { lost.push_back(p), why.push_back(w); };
  UploaderConfig c = config(false);
  c.resend_budget = 50000;  // a segment and a half
  c.high_water = 4096;
  Uploader up(c, ev);
  Net net(up, server);
  net.bytes_per_ms = 10;  // 10 KB/s: a 30 KB segment takes three seconds, one comes every second
  ingest::IngestConfig ic;
  ic.interface = ingest::Interface::dash;
  ic.segments.segment_ms = 1000;
  ingest::IngestSession session(ic, up);
  std::string error;
  const int64_t t0 = 1765000000000;
  CHECK(session.add_track(track(), &error) && session.start(0, t0, &error));
  Bytes frame(1000, 0x11);  // one IDR slice, length-prefixed (996)
  frame[0] = 0, frame[1] = 0, frame[2] = 0x03, frame[3] = 0xE4, frame[4] = 0x65, frame[5] = 0x88;
  size_t replaced = 0;
  for (int f = 0; f < 600; f++) {
    CHECK(session.push(0, frame.data(), frame.size(), uint64_t(f) * 3000, f % 30 == 0, t0 + f * 33, &error));
    for (; replaced < lost.size(); replaced++) CHECK(session.replace_lost(lost[replaced], &error));
    net.advance(33);
  }
  CHECK(session.finish(600 * 3000, t0 + 20000, &error));
  for (int k = 0; k < 400 && !up.idle(); k++) {  // as the recorder does: each loss replaced at once
    for (; replaced < lost.size(); replaced++) CHECK(session.replace_lost(lost[replaced], &error));
    net.advance(100);
  }
  CHECK(!lost.empty());
  for (const auto& w : why) CHECK(w.find("cut while sending") == std::string::npos);  // never the one being sent
  // C1.25c: the reason says how far behind the uplink was.
  for (const auto& w : why) CHECK(w.find(" KB kept of 48 KB)") != std::string::npos);
  size_t whole = 0;
  for (int n = 1; n <= 20; n++) {
    const std::string p = "video/segment-" + std::to_string(n) + ".cmfv";
    CHECK(server.store.count(p) == 1);
    if (server.store[p].size() > 20000) whole++;
  }
  CHECK(whole >= 4);  // about one in three gets through
  // The segments reached the server in order of their numbers.
  int last = 0;
  for (const auto& l : server.log) {
    const size_t at = l.find("video/segment-");
    if (at == std::string::npos) continue;
    const int n = std::atoi(l.c_str() + at + 14);
    CHECK(n == last + 1);
    last = n;
  }
  CHECK(last == 20);
}

// The segments a static MPD names (one Representation), or -1 if it is not a static MPD.
int mpd_segments(const Bytes& text) {
  auto m = dash::parse_mpd(std::string_view(reinterpret_cast<const char*>(text.data()), text.size()));
  if (!m || m->dynamic || m->periods.empty() || m->periods[0].sets.empty() ||
      m->periods[0].sets[0].representations.empty())
    return -1;
  auto list = dash::list_segments(m->periods[0].sets[0].representations[0], m->duration);
  return list ? int(list->size()) : -1;
}

// C1.23b: Matter's Inactive — queued uploads dropped, the one on the wire cancelled (RST_STREAM),
// then a closing MPD naming only what arrived. Over a slow link, so all three kinds exist.
TEST(upload_abort_cancels_and_the_closing_manifest_names_only_what_arrived) {
  clock_for_tests();
  Server server(false);
  std::set<std::string> missing;
  UploaderEvents ev;
  ev.on_answer = [&](const std::string& p, int st, int) {
    if (st / 100 == 2) missing.erase(p);
  };
  ev.on_lost = [&](const std::string& p, const std::string&) { missing.insert(p); };
  UploaderConfig c = config(false);
  Uploader up(c, ev);
  Net net(up, server);
  net.bytes_per_ms = 10;  // a 30 KB segment takes three seconds
  ingest::IngestConfig ic;
  ic.interface = ingest::Interface::dash;
  ic.segments.segment_ms = 1000;
  ingest::IngestSession session(ic, up);
  std::string error;
  const int64_t t0 = 1765000000000;
  CHECK(session.add_track(track(), &error) && session.start(0, t0, &error));
  Bytes frame(1000, 0x11);  // one IDR slice, length-prefixed (996)
  frame[0] = 0, frame[1] = 0, frame[2] = 0x03, frame[3] = 0xE4, frame[4] = 0x65, frame[5] = 0x88;
  for (int f = 0; f < 210; f++) {  // 7 s
    CHECK(session.push(0, frame.data(), frame.size(), uint64_t(f) * 3000, f % 30 == 0, t0 + f * 33, &error));
    net.advance(33);
  }
  CHECK(server.store.count("video/segment-1.cmfv") == 1);  // arrived
  CHECK(up.pending() >= 3);                                // one on the wire, more queued
  const std::vector<std::string> gone = up.cancel_all();
  CHECK(gone.size() >= 3);
  CHECK(up.pending() == 0);
  missing.insert(gone.begin(), gone.end());
  size_t kept = 0;
  CHECK(session.abort([&](const std::string& p) { return missing.count(p) == 0; }, t0 + 7000, &kept, &error));
  CHECK(kept >= 1 && kept < 6);
  CHECK(!session.replace_lost("video/segment-2.cmfv", &error));  // nothing more is sent after a stop
  CHECK(!session.push(0, frame.data(), frame.size(), 211 * 3000, false, t0 + 7100, &error));
  net.bytes_per_ms = 0;
  for (int k = 0; k < 100 && !up.idle(); k++) net.advance(100);
  CHECK(up.idle());
  CHECK_EQ(server.open, 0);  // the cancelled requests are gone on the server too
  CHECK_EQ(mpd_segments(server.store["manifest.mpd"]), int(kept));  // static, and only those
  for (size_t n = 1; n <= kept; n++) CHECK(server.store.count("video/segment-" + std::to_string(n) + ".cmfv") == 1);
  // The next one may be on the server all the same: stored, its answer still on the way when the
  // stop came. Unknown to the sender, so unnamed — the manifest names only what is KNOWN to be there.
  CHECK(up.lost() == 0);  // cancelled is not lost: nothing was replaced
}

// C1.23b: a server that goes silent (frozen, or the path gone) is noticed by a PING within about
// two stall periods — not after TCP's minutes — and the uploads resume when it is back.
TEST(upload_a_silent_connection_is_noticed_and_resumed) {
  clock_for_tests();
  Server server(false);
  std::vector<std::string> states;
  UploaderEvents ev;
  ev.on_state = [&](State s, const std::string& w) { states.push_back(std::string(state_name(s)) + ": " + w); };
  UploaderConfig c = config(false);
  c.stall_ms = 1000;
  Uploader up(c, ev);
  Net net(up, server);
  ingest::IngestConfig ic;
  ic.interface = ingest::Interface::dash;
  ic.segments.segment_ms = 1000;
  ingest::IngestSession session(ic, up);
  std::string error;
  const int64_t t0 = 1765000000000;
  CHECK(session.add_track(track(), &error) && session.start(0, t0, &error));
  Bytes frame(1000, 0x11);
  frame[0] = 0, frame[1] = 0, frame[2] = 0x03, frame[3] = 0xE4, frame[4] = 0x65, frame[5] = 0x88;
  int64_t silent_at = 0, noticed_at = 0;
  for (int f = 0; f < 300; f++) {  // 10 s; silent from 3 s to 6 s
    if (f == 90) net.black_hole = true, silent_at = net.now;
    if (f == 180) net.black_hole = false;
    CHECK(session.push(0, frame.data(), frame.size(), uint64_t(f) * 3000, f % 30 == 0, t0 + f * 33, &error));
    net.advance(33);
    if (!noticed_at && up.state() == State::waiting) noticed_at = net.now;
  }
  CHECK(session.finish(300 * 3000, t0 + 10000, &error));
  for (int k = 0; k < 100 && !up.idle(); k++) net.advance(100);
  CHECK(noticed_at > 0);
  CHECK(noticed_at - silent_at >= 1000 && noticed_at - silent_at <= 2600);  // silence, then the PING's wait
  bool said = false;
  for (const auto& s : states) said = said || s.find("no answer to a PING") != std::string::npos;
  CHECK(said);
  CHECK(up.connections() >= 2);
  CHECK(up.lost() == 0);  // the budget held everything: resent on the new connection
  for (int n = 1; n <= 10; n++) CHECK(server.store.count("video/segment-" + std::to_string(n) + ".cmfv") == 1);
}

// C1.23b: a slow link is not a silent one — the PING waits behind held output and is answered.
TEST(upload_a_slow_link_is_not_taken_for_a_dead_one) {
  clock_for_tests();
  Server server(false);
  UploaderEvents ev;
  UploaderConfig c = config(false);
  c.stall_ms = 300;
  Uploader up(c, ev);
  Net net(up, server);
  net.bytes_per_ms = 4;  // 30 KB segments take 7.5 s each; output waits behind the limit
  ingest::IngestConfig ic;
  ic.interface = ingest::Interface::dash;
  ic.segments.segment_ms = 1000;
  ingest::IngestSession session(ic, up);
  std::string error;
  const int64_t t0 = 1765000000000;
  CHECK(session.add_track(track(), &error) && session.start(0, t0, &error));
  Bytes frame(1000, 0x11);
  frame[0] = 0, frame[1] = 0, frame[2] = 0x03, frame[3] = 0xE4, frame[4] = 0x65, frame[5] = 0x88;
  for (int f = 0; f < 120; f++) {
    CHECK(session.push(0, frame.data(), frame.size(), uint64_t(f) * 3000, f % 30 == 0, t0 + f * 33, &error));
    net.advance(33);
  }
  for (int k = 0; k < 400; k++) net.advance(33);
  CHECK_EQ(up.connections(), uint64_t(1));  // never declared dead
  CHECK(server.store.count("video/segment-1.cmfv") == 1);
}

// C1.23a: a lost segment is replaced by filler of the same number and span (slat) — so the
// receiver ends with EVERY segment the manifests name, and a player never meets a 404.
TEST(upload_lost_segments_are_replaced_by_filler) {
  clock_for_tests();
  Server server(false);
  std::vector<std::string> lost;
  UploaderEvents ev;
  ev.on_lost = [&](const std::string& p, const std::string&) { lost.push_back(p); };
  UploaderConfig c = config(false);
  c.resend_budget = 30000;
  Uploader up(c, ev);
  Net net(up, server);
  ingest::IngestConfig ic;
  ic.interface = ingest::Interface::dash;
  ic.segments.segment_ms = 1000;
  ingest::IngestSession session(ic, up);
  std::string error;
  const int64_t t0 = 1765000000000;
  CHECK(session.add_track(track(), &error) && session.start(0, t0, &error));
  Bytes frame(400, 0x11);
  frame[0] = 0, frame[1] = 0, frame[2] = 0x01, frame[3] = 0x8C, frame[4] = 0x65, frame[5] = 0x88;
  size_t replaced = 0;
  for (int f = 0; f < 300; f++) {
    if (f == 36) net.cut(), net.down = true;
    if (f == 225) net.down = false;
    CHECK(session.push(0, frame.data(), frame.size(), uint64_t(f) * 3000, f % 30 == 0, t0 + f * 33, &error));
    // What the recorder does on each loss (on its loop, after the uploader's call returned).
    for (; replaced < lost.size(); replaced++) {
      const bool ok = session.replace_lost(lost[replaced], &error);
      CHECK(ok);
    }
    net.advance(33);
  }
  CHECK(session.finish(300 * 3000, t0 + 10000, &error));
  for (int k = 0; k < 40 && !up.idle(); k++) net.advance(1000);
  CHECK(!lost.empty());
  // Every segment is there; the replaced ones are small, marked slat, and valid CMAF (the receiver checked).
  for (int n = 1; n <= 10; n++) CHECK(server.store.count("video/segment-" + std::to_string(n) + ".cmfv") == 1);
  for (const auto& p : lost) {
    const Bytes& b = server.store[p];
    CHECK(b.size() < 6000);
    CHECK(std::search(b.begin(), b.end(), std::begin("slat"), std::begin("slat") + 4) != b.end());
  }
  CHECK(!session.replace_lost("video/segment-99.cmfv", &error));  // not one of its segments
}

TEST(upload_a_tls13_session_ticket_does_not_stop_the_uploads) {
  // Found on the P4 against connectedhomeip's push_av_server (Python ssl sends a session ticket
  // after the handshake): mbedTLS answers WANT_READ when it meets the ticket and expects another
  // read; taking that for "nothing to read" left the server's answers unread — the segments waited
  // for their header's answer and nothing was uploaded — and the next write then failed the
  // connection, and pull() used the TLS session that failure had just put away (a crash).
  clock_for_tests();
  for (auto i : {ingest::Interface::cmaf, ingest::Interface::dash}) {
    Server server;
    server.issue_tickets = true;
    std::vector<std::string> states;
    UploaderEvents ev;
    ev.on_state = [&](State s, const std::string& why) { states.push_back(std::string(state_name(s)) + " " + why); };
    UploaderConfig uc = config();
    uc.tls.offer_psk_modes = true;  // so that the mbedTLS test server sends its tickets
    Uploader up(uc, ev);
    Net net(up, server);
    Collect expected;
    std::string error;
    CHECK(record(i, expected, 4, [](int) {}, &error));
    CHECK(record(i, up, 4, [&](int) { net.advance(33); }, &error));
    CHECK_EQ(error, "");
    net.pump();
    CHECK(up.idle());
    CHECK(server.store == expected.tree);
    CHECK_EQ(up.connections(), uint64_t(1));  // never lost
    for (const std::string& s : states) CHECK(s.rfind("waiting", 0) != 0 && s.rfind("failed", 0) != 0);
  }
}
