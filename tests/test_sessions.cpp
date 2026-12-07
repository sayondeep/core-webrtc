// Step 38: several viewers at once — one camera, a table of sessions.
//
//   viewer PeerConnections  <-- Messages with a session id -->  LocalStreamer
//   (in this process, loopback ICE, real DTLS and SRTP)          (one Session each)
//
// Also the two places that name sessions on the signaling side: the bridge
// (held messages per session, a restarted program noticed by its epoch) and
// the WebSocket harness (an id per call attempt, stamped by the harness).

#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/loop.h"
#include "core/tcp.h"
#include "harness/ws_signaling.h"
#include "media/file_source.h"
#include "media/frame_bus.h"
#include "link/link.h"
#include "pc/bridge.h"
#include "pc/local_streamer.h"
#include "pc/peer_connection.h"
#include "rtp/h264_depacketizer.h"
#include "rtp/rtcp.h"
#include "rtp/rtp.h"
#include "h264/nal.h"
#include "test.h"
#include "test_data.h"
#include "ws/websocket.h"

using namespace wr;
using pc::EndReason;
using pc::Message;
using pc::MessageType;
using pc::SessionId;

namespace {

// Runs the loop until `done` or `max_ms`; leaves no timer behind.
void run_until(EventLoop& loop, std::function<bool()> done, int64_t max_ms) {
  EventLoop::TimerId tick = 0;
  std::function<void()> check = [&] {
    tick = 0;
    if (done()) return loop.stop();
    tick = loop.add_timer(2, check);
  };
  tick = loop.add_timer(2, check);
  EventLoop::TimerId stop = loop.add_timer(max_ms, [&] {
    stop = 0;
    loop.stop();
  });
  loop.run();
  if (tick) loop.cancel_timer(tick);
  if (stop) loop.cancel_timer(stop);
}
void run_for(EventLoop& loop, int64_t ms) {
  run_until(loop, [] { return false; }, ms);
}

pc::Configuration endpoint(bool camera) {
  pc::Configuration c;
  c.media.push_back(pc::camera_video_capability());
  c.ice.loopback_only = true;
  if (!camera) {
    c.media[0].can_send = false;
    c.media[0].can_recv = true;
    c.media[0].rids.clear();
  }
  return c;
}

std::vector<Bytes> nals(const Bytes& b) {
  std::vector<Bytes> v;
  for (const h264::NalUnit& n : h264::split_annex_b(b.data(), b.size())) v.emplace_back(n.data, n.data + n.size);
  return v;
}

// One viewer: a PeerConnection that offers (button 1 of call.html) in its own session.
struct Viewer {
  SessionId id;
  pc::LocalStreamer& camera;
  std::unique_ptr<pc::PeerConnection> pc;
  rtp::H264Depacketizer depack;
  std::vector<rtp::DepacketizedFrame> frames;
  uint32_t ssrc_seen = 0;
  std::vector<Message> byes;  // what the camera said to end it

  Viewer(EventLoop& loop, pc::LocalStreamer& cam, SessionId session, pc::Configuration config = endpoint(false))
      : id(session), camera(cam), pc(std::make_unique<pc::PeerConnection>(loop, config)) {
    pc->on_ice_candidate = [this](const pc::IceCandidate& c) {
      Message m;
      m.type = MessageType::Candidate;
      m.session = id;
      m.candidate = c;
      camera.handle(m);
    };
    pc->on_rtp = [this](const uint8_t* p, size_t len) {
      rtp::Header h;
      size_t off, plen;
      if (rtp::parse_header(p, len, h, off, plen)) ssrc_seen = h.ssrc;
      rtp::DepacketizedFrame f;
      if (depack.push(p, len, f)) frames.push_back(std::move(f));
    };
  }
  void offer() {
    auto o = pc->create_offer();
    CHECK(o && pc->set_local_description(*o));
    if (!o) return;
    Message m;
    m.type = MessageType::Offer;
    m.session = id;
    m.sdp = o->sdp;
    camera.handle(m);
  }
  // The camera's messages for this session.
  void from_camera(const Message& m) {
    if (m.type == MessageType::Bye) byes.push_back(m);
    if (!pc) return;  // the viewer is gone (a killed tab)
    if (m.type == MessageType::Answer) pc->set_remote_description({pc::SdpType::Answer, m.sdp});
    if (m.type == MessageType::Candidate) pc->add_ice_candidate(m.candidate);
  }
  bool connected() const { return pc && pc->connection_state() == pc::ConnectionState::Connected; }
};

// The camera's outgoing messages, routed by session; the ones for nobody kept.
struct Router {
  std::map<SessionId, Viewer*> viewers;
  std::vector<Message> unrouted;
  void operator()(const Message& m) {
    auto it = viewers.find(m.session);
    if (it == viewers.end()) unrouted.push_back(m);
    else it->second->from_camera(m);
  }
};

// Records every frame the source publishes: what each viewer must have got.
struct Recorder : media::FrameSink {
  std::vector<std::vector<Bytes>> frames;
  void on_frame(const media::FramePtr& f) override { frames.push_back(nals(f->data)); }
};

// The viewer's frames are a contiguous run of what was published: every
// frame, in order, nothing changed. (Where it starts depends on when it joined.)
// On failure it prints why, for the best starting point it found.
bool same_as_published(const Viewer& v, const Recorder& r) {
  if (v.frames.empty()) return false;
  std::vector<Bytes> first = nals(v.frames[0].annex_b);
  size_t best_k = 0, best_run = 0;
  std::string best_why = "the first frame was never published";
  for (size_t k = 0; k < r.frames.size(); k++) {
    if (r.frames[k] != first) continue;
    size_t i = 0;
    std::string why;
    for (; i < v.frames.size() && k + i < r.frames.size(); i++) {
      if (!v.frames[i].complete) why = "incomplete";
      else if (v.frames[i].gap_before) why = "gap before it";
      else if (nals(v.frames[i].annex_b) != r.frames[k + i]) why = "different content";
      if (!why.empty()) break;
    }
    if (why.empty()) return true;
    if (i >= best_run) best_run = i, best_k = k, best_why = why;
  }
  std::printf("    viewer #%u: %zu frames, matched from published frame %zu for %zu frames, then frame %zu: %s\n",
              unsigned(v.id), v.frames.size(), best_k, best_run, best_run, best_why.c_str());
  return false;
}

const Message* find_bye(const std::vector<Message>& ms, SessionId id) {
  for (const Message& m : ms)
    if (m.type == MessageType::Bye && m.session == id) return &m;
  return nullptr;
}

}  // namespace

TEST(sessions_three_viewers_one_camera_and_a_fourth_refused) {
  EventLoop loop;
  std::string clip_text = test_data("h264_baseline_320x180.h264");
  Bytes clip(clip_text.begin(), clip_text.end());
  // Real time (30 fps). At 3x (90 fps) the P4, running three senders AND
  // three receivers in one loop, now and then overflowed the loopback's small
  // UDP queue: a frame with a lost packet is not "identical", even when NACK
  // repairs it a moment later. That is the network's doing, not this test's subject.
  media::FileSource source(loop, clip, 30, /*repeat=*/true);
  media::FrameBus bus(&source);
  Recorder recorder;

  std::vector<std::string> log;
  pc::LocalStreamer camera(loop, endpoint(true));
  rtp::Pacer::Config pacing;
  pacing.rate_bps = 5'000'000;
  camera.set_video(&bus, pacing);
  camera.set_max_sessions(3);
  camera.on_log = [&](const std::string& s) { log.push_back(s); };
  std::vector<std::pair<SessionId, EndReason>> ended;
  camera.on_session_ended = [&](SessionId id, EndReason r) { ended.push_back({id, r}); };
  Router router;
  camera.on_message = [&](const Message& m) { router(m); };

  bus.attach(&recorder);  // first: it sees every frame
  // Ids as a signaling part hands them out: anything but 0, not in order.
  Viewer a(loop, camera, 17), b(loop, camera, 4711), c(loop, camera, 2), d(loop, camera, 9);
  for (Viewer* v : {&a, &b, &c, &d}) router.viewers[v->id] = v;
  a.offer();
  b.offer();
  c.offer();
  CHECK_EQ(camera.session_count(), size_t(3));
  d.offer();  // one too many
  CHECK_EQ(camera.session_count(), size_t(3));
  CHECK_EQ(d.byes.size(), size_t(1));
  if (!d.byes.empty()) CHECK(d.byes[0].reason == EndReason::OutOfResources);
  CHECK_EQ(camera.sessions_refused(), uint64_t(1));
  CHECK(camera.session(9) == nullptr);

  run_until(loop, [&] { return a.frames.size() >= 30 && b.frames.size() >= 30 && c.frames.size() >= 30; }, 10000);
  CHECK(a.connected() && b.connected() && c.connected());
  CHECK(!d.connected());
  CHECK_EQ(bus.sink_count(), size_t(4));  // the recorder and three senders

  // Each viewer: its own stream (SSRC), every frame, identical to what the source published.
  std::set<uint32_t> ssrcs;
  for (Viewer* v : {&a, &b, &c}) {
    const pc::LocalStreamer::Session* s = camera.session(v->id);
    CHECK(s != nullptr);
    if (!s) continue;
    auto p = s->peer_connection()->send_parameters("video");
    CHECK(p.has_value() && p->ssrc == v->ssrc_seen);
    ssrcs.insert(v->ssrc_seen);
    CHECK(!v->frames.empty() && v->frames[0].keyframe);  // the first decodable thing
    CHECK(same_as_published(*v, recorder));
  }
  CHECK_EQ(ssrcs.size(), size_t(3));

  // A PLI from one viewer is counted by ITS session only; the one encoder
  // then sends its keyframe to everybody (nothing else could happen).
  {
    const rtp::KeyframeRequests* kb = camera.session(4711)->keyframe_requests();
    const uint64_t before_b = kb->counters().requests;
    const uint64_t before_a = camera.session(17)->keyframe_requests()->counters().requests;
    Bytes rtcp;
    rtp::rtcp::write_rr(rtcp, 0x11111111);
    rtp::rtcp::write_pli(rtcp, 0x11111111, b.ssrc_seen);
    CHECK(b.pc->send_rtcp(rtcp.data(), rtcp.size()));
    run_for(loop, 100);
    CHECK_EQ(camera.session(4711)->keyframe_requests()->counters().requests, before_b + 1);
    CHECK_EQ(camera.session(17)->keyframe_requests()->counters().requests, before_a);
  }

  // Viewer b hangs up: a and c go on, b gets nothing more.
  Message bye;
  bye.type = MessageType::Bye;
  bye.session = 4711;
  bye.reason = EndReason::Hangup;
  camera.handle(bye);
  CHECK_EQ(camera.session_count(), size_t(2));
  CHECK_EQ(bus.sink_count(), size_t(3));
  CHECK(b.byes.empty());  // it said bye itself: no answer
  size_t a0 = a.frames.size(), b0 = b.frames.size(), c0 = c.frames.size();
  run_for(loop, 600);  // ~18 frames at 30 fps
  CHECK(a.frames.size() > a0 + 10 && c.frames.size() > c0 + 10);
  CHECK(b.frames.size() <= b0 + 2);  // at most what was on the wire already
  CHECK(same_as_published(a, recorder) && same_as_published(c, recorder));

  // Its slot is free again: d, refused before, gets in now.
  d.byes.clear();
  d.pc = std::make_unique<pc::PeerConnection>(loop, endpoint(false));
  Viewer d2(loop, camera, 9);
  router.viewers[9] = &d2;
  d2.offer();
  CHECK_EQ(camera.session_count(), size_t(3));
  run_until(loop, [&] { return d2.frames.size() >= 10; }, 5000);
  CHECK(d2.connected() && !d2.frames.empty() && d2.frames[0].keyframe);

  // The last sender gone, the source stops.
  bus.detach(&recorder);
  for (SessionId id : {SessionId(17), SessionId(2), SessionId(9)}) {
    bye.session = id;
    camera.handle(bye);
  }
  CHECK_EQ(camera.session_count(), size_t(0));
  CHECK_EQ(bus.sink_count(), size_t(0));
  CHECK(!source.running());
  CHECK_EQ(ended.size(), size_t(4));
  CHECK(router.unrouted.empty());
}

TEST(sessions_a_viewer_that_vanishes_is_reaped_and_its_slot_freed) {
  EventLoop loop;
  pc::Configuration cam = endpoint(true);
  cam.consent_interval_ms = 100;  // consent lost after 1 s instead of 30
  cam.consent_timeout_ms = 1000;
  pc::LocalStreamer camera(loop, cam);
  camera.set_max_sessions(1);
  Router router;
  camera.on_message = [&](const Message& m) { router(m); };

  Viewer v(loop, camera, 5);
  router.viewers[5] = &v;
  v.offer();
  run_until(loop, [&] { return v.connected(); }, 3000);
  CHECK(v.connected());
  // The tab is killed: no bye, no close_notify, the viewer is simply gone.
  v.pc.reset();
  run_until(loop, [&] { return camera.session_count() == 0; }, 4000);
  CHECK_EQ(camera.session_count(), size_t(0));
  const Message* bye = find_bye(v.byes, 5);
  CHECK(bye && bye->reason == EndReason::Failed);  // the camera tells signaling: free the viewer

  // The one slot is free: the next viewer gets in.
  Viewer w(loop, camera, 6);
  router.viewers[6] = &w;
  w.offer();
  run_until(loop, [&] { return w.connected(); }, 3000);
  CHECK(w.connected());
  CHECK(w.byes.empty());
}

TEST(sessions_a_viewer_that_closes_dtls_has_hung_up) {
  EventLoop loop;
  pc::LocalStreamer camera(loop, endpoint(true));
  Router router;
  camera.on_message = [&](const Message& m) { router(m); };
  Viewer v(loop, camera, 8);
  router.viewers[8] = &v;
  v.offer();
  run_until(loop, [&] { return v.connected() && camera.session(8) &&
                               camera.session(8)->peer_connection()->connection_state() == pc::ConnectionState::Connected; },
            3000);
  v.pc->close();  // close_notify reaches the camera
  run_until(loop, [&] { return camera.session_count() == 0; }, 2000);
  CHECK_EQ(camera.session_count(), size_t(0));
  const Message* bye = find_bye(v.byes, 8);
  CHECK(bye && bye->reason == EndReason::Hangup);
}

TEST(sessions_one_that_never_connects_times_out) {
  EventLoop loop;
  pc::LocalStreamer camera(loop, endpoint(true));
  camera.set_setup_timeout_ms(300);
  std::vector<Message> out;
  camera.on_message = [&](const Message& m) { out.push_back(m); };
  // A viewer that offers and is never heard of again: our answer goes nowhere.
  Viewer v(loop, camera, 3);
  v.pc->on_ice_candidate = nullptr;
  v.offer();
  CHECK_EQ(camera.session_count(), size_t(1));
  run_until(loop, [&] { return camera.session_count() == 0; }, 2000);
  CHECK_EQ(camera.session_count(), size_t(0));
  const Message* bye = find_bye(out, 3);
  CHECK(bye && bye->reason == EndReason::SetupTimeout);
}

TEST(sessions_a_bye_from_inside_the_sessions_own_callback_is_safe) {
  // The harness case: we send a candidate, the WebSocket send fails, the page
  // is reported gone, and Bye arrives while on_ice_candidate is still running.
  EventLoop loop;
  pc::LocalStreamer camera(loop, endpoint(true));
  int candidates = 0, after = 0;
  bool removed_inside = false;
  Viewer v(loop, camera, 12);
  camera.on_message = [&](const Message& m) {
    if (m.type == MessageType::Answer) v.pc->set_remote_description({pc::SdpType::Answer, m.sdp});
    if (m.type != MessageType::Candidate) return;
    if (candidates++ > 0) {
      after++;  // nothing more may come from a removed session
      return;
    }
    Message bye;
    bye.type = MessageType::Bye;
    bye.session = m.session;
    camera.handle(bye);  // re-entrant: the session's PeerConnection is on the stack
    removed_inside = camera.session_count() == 0;
  };
  v.offer();
  run_for(loop, 300);  // the candidates come from the loop; then the graveyard is emptied
  CHECK(candidates >= 1);
  CHECK(removed_inside);
  CHECK_EQ(after, 0);
  CHECK_EQ(camera.session_count(), size_t(0));
  // And the same id may start again.
  v.pc = std::make_unique<pc::PeerConnection>(loop, endpoint(false));
  camera.on_message = [&](const Message& m) { v.from_camera(m); };
  v.pc->on_ice_candidate = [&](const pc::IceCandidate& c) {
    Message m;
    m.type = MessageType::Candidate;
    m.session = 12;
    m.candidate = c;
    camera.handle(m);
  };
  v.offer();
  run_until(loop, [&] { return v.connected(); }, 3000);
  CHECK(v.connected());
}

TEST(sessions_messages_for_unknown_sessions_are_ignored) {
  EventLoop loop;
  pc::LocalStreamer camera(loop, endpoint(true));
  std::vector<Message> out;
  camera.on_message = [&](const Message& m) { out.push_back(m); };
  Message m;
  m.session = 77;
  for (MessageType t : {MessageType::Answer, MessageType::Candidate, MessageType::EndOfCandidates, MessageType::Bye}) {
    m.type = t;
    m.sdp = "v=0\r\n";
    camera.handle(m);
  }
  CHECK(out.empty());  // never answered: a Bye for a Bye would bounce for ever
  CHECK_EQ(camera.session_count(), size_t(0));
  // A broken offer: the session is created, fails, and is ended with a reason.
  m.type = MessageType::Offer;
  m.sdp = "this is not SDP";
  camera.handle(m);
  CHECK_EQ(camera.session_count(), size_t(0));
  const Message* bye = find_bye(out, 77);
  CHECK(bye && bye->reason == EndReason::Failed);
  run_for(loop, 20);  // the graveyard
}

// ---- the bridge: a restarted program is noticed by its epoch --------------------------------

TEST(bridge_notices_a_restarted_streamer_and_ends_its_sessions) {
  struct Holder {
    EventLoop loop;
    link::InProcessLink s{loop}, c{loop};
  } h;
  link::InProcessLink::pair(h.s, h.c);
  pc::BridgeStreamer bridge(h.s);
  std::vector<Message> to_viewers;
  bridge.on_message = [&](const Message& m) { to_viewers.push_back(m); };
  std::vector<Message> to_camera;
  auto first = std::make_unique<pc::BridgeSignaling>(h.c);
  first->set_max_sessions(3);
  first->on_message = [&](const Message& m) { to_camera.push_back(m); };

  h.s.set_up(true);
  run_for(h.loop, 20);
  CHECK(bridge.streamer_ready());
  CHECK_EQ(int(bridge.max_sessions()), 3);
  Message req;
  req.type = MessageType::RequestOffer;
  req.session = 7;
  bridge.handle(req);
  run_for(h.loop, 20);
  CHECK_EQ(to_camera.size(), size_t(1));
  CHECK_EQ(bridge.sessions(), size_t(1));

  // The link bounces: the same streamer, nothing ends.
  h.s.set_up(false);
  h.s.set_up(true);
  run_for(h.loop, 20);
  CHECK(to_viewers.empty());

  // The streaming program restarts: a new bridge on that side, a new epoch.
  h.s.set_up(false);
  first.reset();
  pc::BridgeSignaling second(h.c);
  h.s.set_up(true);
  run_for(h.loop, 20);
  CHECK(bridge.streamer_ready());
  const Message* bye = find_bye(to_viewers, 7);
  CHECK(bye && bye->reason == EndReason::Failed);
  CHECK_EQ(bridge.sessions(), size_t(0));
}

TEST(bridge_notices_a_restarted_signaling_part_and_ends_the_orphans) {
  struct Holder {
    EventLoop loop;
    link::InProcessLink s{loop}, c{loop};
  } h;
  link::InProcessLink::pair(h.s, h.c);
  pc::BridgeSignaling bridge(h.c);
  std::vector<Message> to_camera;
  bridge.on_message = [&](const Message& m) { to_camera.push_back(m); };
  auto first = std::make_unique<pc::BridgeStreamer>(h.s);

  h.s.set_up(true);
  run_for(h.loop, 20);
  Message req;
  req.type = MessageType::RequestOffer;
  req.session = 21;
  first->handle(req);
  Message answer;  // the camera's side of the session crossing back
  answer.type = MessageType::Offer;
  answer.session = 21;
  answer.sdp = "v=0\r\n";
  bridge.send(answer);
  run_for(h.loop, 20);
  CHECK_EQ(bridge.sessions(), size_t(1));

  h.s.set_up(false);
  h.s.set_up(true);  // a bounce: same signaling program
  run_for(h.loop, 20);
  CHECK(find_bye(to_camera, 21) == nullptr);

  h.s.set_up(false);
  first.reset();  // the signaling program restarts and forgets its viewers
  pc::BridgeStreamer second(h.s);
  h.s.set_up(true);
  run_for(h.loop, 20);
  CHECK(find_bye(to_camera, 21) != nullptr);  // the camera frees the slot now, not after 30 s of consent
  CHECK_EQ(bridge.sessions(), size_t(0));
}

// ---- the WebSocket harness: real pages, an id per call attempt ------------------------------

namespace {

// A minimal WebSocket client, as a page would be (masked frames, text).
struct Page {
  TcpConnection conn;
  std::string in;
  bool upgraded = false;
  ws::FrameParser parser{/*require_mask=*/false};
  std::vector<std::string> got;
  bool closed = false;

  bool open(uint16_t port) {
    auto c = TcpConnection::connect(*SocketAddr::from_ipv4("127.0.0.1", port));
    if (!c) return false;
    conn = std::move(*c);
    return conn.send(std::string("GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"));
  }
  void say(const std::string& text) {
    const uint8_t mask[4] = {1, 2, 3, 4};
    conn.send(ws::encode_frame(ws::Opcode::Text, text, true, mask));
  }
  void poll() {
    uint8_t buf[4096];
    for (;;) {
      long n = conn.recv(buf, sizeof buf);
      if (n == TcpConnection::kWouldBlock) break;
      if (n <= 0) {
        closed = true;
        break;
      }
      if (upgraded) {
        parser.feed(buf, size_t(n));
        continue;
      }
      in.append(reinterpret_cast<char*>(buf), size_t(n));
      size_t end = in.find("\r\n\r\n");
      if (end == std::string::npos) continue;
      upgraded = true;
      std::string rest = in.substr(end + 4);
      parser.feed(reinterpret_cast<const uint8_t*>(rest.data()), rest.size());
    }
    ws::Frame f;
    while (parser.next(f) == ws::FrameParser::Status::Frame)
      if (f.opcode == ws::Opcode::Text) got.push_back(f.payload);
  }
  bool has(const std::string& part) const {
    for (const std::string& s : got)
      if (s.find(part) != std::string::npos) return true;
    return false;
  }
};

uint16_t free_port() {
  TcpListener probe;
  probe.listen(0, "127.0.0.1");
  return probe.local_addr().port();
}

SessionId session_in_welcome(const Page& p) {
  for (const std::string& s : p.got) {
    size_t at = s.find("\"session\":");
    if (s.find("welcome") != std::string::npos && at != std::string::npos) return SessionId(std::atoi(s.c_str() + at + 10));
  }
  return 0;
}

}  // namespace

TEST(harness_json_bye_carries_the_reason) {
  Message bye;
  bye.type = MessageType::Bye;
  CHECK_EQ(harness::to_json(bye), std::string("{\"type\":\"bye\"}"));
  bye.reason = EndReason::OutOfResources;
  CHECK_EQ(harness::to_json(bye), std::string("{\"type\":\"bye\",\"reason\":\"out-of-resources\"}"));
  auto m = harness::from_json("{\"type\":\"bye\"}");
  CHECK(m && m->type == MessageType::Bye && m->reason == EndReason::Hangup);
}

TEST(harness_names_a_session_per_page_and_per_call_attempt) {
  EventLoop loop;
  harness::WsSignaling signaling(loop, [](const std::string&) { return http::text_response(404, "Not Found", ""); });
  signaling.set_max_viewers(2);
  std::vector<Message> to_streamer;
  std::vector<SessionId> joined, left;
  signaling.on_message = [&](const Message& m) { to_streamer.push_back(m); };
  signaling.on_viewer_joined = [&](SessionId id) { joined.push_back(id); };
  signaling.on_viewer_left = [&](SessionId id) { left.push_back(id); };
  uint16_t port = free_port();
  CHECK(signaling.listen(port));

  Page a, b, c;
  CHECK(a.open(port) && b.open(port));
  auto pump = [&](int ms) {
    run_until(loop, [&] {
      for (Page* p : {&a, &b, &c})
        if (p->conn.fd() >= 0) p->poll();
      return false;
    }, ms);
  };
  pump(50);
  CHECK(c.open(port));  // a third page: over max_viewers
  pump(50);
  CHECK_EQ(signaling.viewers(), size_t(2));
  CHECK(c.has("\"full\""));
  SessionId sa = session_in_welcome(a), sb = session_in_welcome(b);
  CHECK(sa != 0 && sb != 0 && sa != sb);
  CHECK_EQ(joined.size(), size_t(2));

  // The page never names its session: the harness stamps it.
  a.say("{\"type\":\"request-offer\"}");
  b.say("{\"type\":\"request-offer\"}");
  pump(50);
  CHECK_EQ(to_streamer.size(), size_t(2));
  std::set<SessionId> seen;
  for (const Message& m : to_streamer) seen.insert(m.session);
  CHECK(seen.count(sa) && seen.count(sb));

  // The streamer's messages go to the page of that session only.
  Message offer;
  offer.type = MessageType::Offer;
  offer.session = sb;
  offer.sdp = "v=0 for b";
  signaling.send(offer);
  pump(50);
  CHECK(b.has("v=0 for b") && !a.has("v=0 for b"));

  // Page a starts over while its session runs: that one ends (Replaced), a new id takes over.
  to_streamer.clear();
  a.say("{\"type\":\"request-offer\"}");
  pump(50);
  CHECK_EQ(to_streamer.size(), size_t(2));
  if (to_streamer.size() == 2) {
    CHECK(to_streamer[0].type == MessageType::Bye && to_streamer[0].session == sa &&
          to_streamer[0].reason == EndReason::Replaced);
    CHECK(to_streamer[1].type == MessageType::RequestOffer && to_streamer[1].session != sa &&
          to_streamer[1].session != 0);
  }
  SessionId sa2 = to_streamer.size() == 2 ? to_streamer[1].session : 0;

  // A late message for the old attempt finds nobody: dropped, and the streamer told.
  to_streamer.clear();
  Message late;
  late.type = MessageType::Candidate;
  late.session = sa;
  signaling.send(late);
  CHECK_EQ(to_streamer.size(), size_t(1));
  if (!to_streamer.empty()) CHECK(to_streamer[0].type == MessageType::Bye && to_streamer[0].session == sa);

  // The camera refuses page b: the page hears why.
  Message full;
  full.type = MessageType::Bye;
  full.session = sb;
  full.reason = EndReason::OutOfResources;
  signaling.send(full);
  pump(50);
  CHECK(b.has("\"reason\":\"out-of-resources\""));

  // Page a vanishes (no bye): the streamer hears it for the CURRENT attempt.
  to_streamer.clear();
  a.conn.close();
  pump(80);
  CHECK_EQ(signaling.viewers(), size_t(1));
  const Message* bye = find_bye(to_streamer, sa2);
  CHECK(bye && bye->reason == EndReason::Unknown);
  // b's session had ended (the camera's bye): closing b sends nothing.
  to_streamer.clear();
  b.conn.close();
  pump(80);
  CHECK(to_streamer.empty());
  CHECK_EQ(left.size(), size_t(2));
}
