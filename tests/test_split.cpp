// Step 17b: the split flavour — messages as bytes, framing, links, bridges,
// the ready handshake. Everything on 127.0.0.1 in one process.

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "link/link.h"
#include "link/tcp_link.h"
#include "pc/bridge.h"
#include "pc/local_streamer.h"
#include "pc/parts.h"
#include "pc/wire.h"
#include "test.h"

using namespace wr;
using pc::Message;
using pc::MessageType;

static Message msg(MessageType t) {
  Message m;
  m.type = t;
  return m;
}

// ---- messages as bytes (pc/wire.h) -----------------------------------------------------

TEST(wire_exact_bytes) {
  // Two machines must agree on every byte, so pin them down.
  // Version 2 (Step 38): version, type, session (u16), fields.
  Message bye = msg(MessageType::Bye);
  bye.session = 0x1234;
  bye.reason = pc::EndReason::OutOfResources;
  Bytes b = pc::encode(bye);
  CHECK_EQ(to_hex(b.data(), b.size()), std::string("02" "06" "1234" "02"));  // version 2, type 6, session, reason 2

  Message ready = msg(MessageType::Ready);
  ready.epoch = 0xa1b2c3d4;
  ready.max_sessions = 3;
  b = pc::encode(ready);
  CHECK_EQ(to_hex(b.data(), b.size()), std::string("0208" "0000" "a1b2c3d4" "03"));  // no session: 0

  Message offer = msg(MessageType::Offer);
  offer.session = 7;
  offer.sdp = "v=0\r\n";
  b = pc::encode(offer);
  CHECK_EQ(to_hex(b.data(), b.size()), std::string("0201" "0007" "00000005" "763d300d0a"));  // str32

  Message ice = msg(MessageType::IceServers);
  ice.policy = ice::TransportPolicy::Relay;
  ice.stun_servers.push_back({"ab", 3478});
  b = pc::encode(ice);
  CHECK_EQ(to_hex(b.data(), b.size()), std::string("0207" "0000" "01" "01" "0002" "6162" "0d96"));  // 3478 = 0x0d96
}

TEST(wire_roundtrip_every_type) {
  Message cand = msg(MessageType::Candidate);
  cand.candidate = {"candidate:1 1 udp 2130706431 192.168.0.105 50000 typ host", "0", 3, "abcd"};
  auto back = pc::decode(pc::encode(cand));
  CHECK(back.has_value() && back->type == MessageType::Candidate);
  CHECK_EQ(back->candidate.candidate, cand.candidate.candidate);
  CHECK_EQ(back->candidate.sdp_mid, std::string("0"));
  CHECK_EQ(back->candidate.sdp_mline_index, 3);
  CHECK_EQ(back->candidate.username_fragment, std::string("abcd"));

  Message answer = msg(MessageType::Answer);
  answer.sdp = std::string(40000, 'x');  // longer than a u16 could count
  back = pc::decode(pc::encode(answer));
  CHECK(back.has_value() && back->sdp.size() == 40000);

  Message ice = msg(MessageType::IceServers);
  ice.stun_servers = {{"stun.l.google.com", 19302}, {"192.168.0.1", 3478}};
  back = pc::decode(pc::encode(ice));
  CHECK(back.has_value() && back->stun_servers.size() == 2);
  CHECK_EQ(back->stun_servers[0].host, std::string("stun.l.google.com"));
  CHECK_EQ(int(back->stun_servers[1].port), 3478);
  CHECK(back->policy == ice::TransportPolicy::All);

  for (MessageType t : {MessageType::EndOfCandidates, MessageType::RequestOffer, MessageType::Bye, MessageType::Ready,
                        MessageType::Hello}) {
    Message m = msg(t);
    m.session = t == MessageType::Ready || t == MessageType::Hello ? 0 : 65535;
    m.epoch = t == MessageType::Ready || t == MessageType::Hello ? 0xfeedf00d : 0;
    back = pc::decode(pc::encode(m));
    CHECK(back.has_value() && back->type == t && back->session == m.session && back->epoch == m.epoch);
  }
  // Step 38: the session and the reason come back.
  for (pc::EndReason r : {pc::EndReason::Unknown, pc::EndReason::Hangup, pc::EndReason::OutOfResources,
                          pc::EndReason::Replaced, pc::EndReason::Failed, pc::EndReason::SetupTimeout}) {
    Message bye = msg(MessageType::Bye);
    bye.session = 4711;
    bye.reason = r;
    back = pc::decode(pc::encode(bye));
    CHECK(back.has_value() && back->session == 4711 && back->reason == r);
  }
  Message ready = msg(MessageType::Ready);
  ready.max_sessions = 3;
  back = pc::decode(pc::encode(ready));
  CHECK(back.has_value() && back->max_sessions == 3);
}

TEST(wire_rejects_what_it_does_not_understand) {
  std::string why;
  CHECK(!pc::decode(from_hex("02"), &why).has_value());          // no type
  CHECK(!pc::decode(from_hex("0206"), &why).has_value());        // no session
  CHECK_EQ(why, std::string("shorter than the header"));
  CHECK(!pc::decode(from_hex("0106000000"), &why).has_value());  // version 1 (Steps 17b-37): a bye then
  CHECK_EQ(why, std::string("unknown wire version"));
  CHECK(!pc::decode(from_hex("02630000"), &why).has_value());    // type 99
  CHECK(!pc::decode(from_hex("02000000"), &why).has_value());    // type 0
  CHECK(!pc::decode(from_hex("0206000000" "00"), &why).has_value());  // a byte too many
  CHECK_EQ(why, std::string("bytes left over after the message"));
  CHECK(!pc::decode(from_hex("02010000" "00000005763d30"), &why).has_value());  // sdp claims 5 bytes, 3 follow
  CHECK(!pc::decode(from_hex("02010000" "ffffffff"), &why).has_value());        // sdp claims 4 GB
  CHECK(!pc::decode(from_hex("02070000" "0211"), &why).has_value());            // policy 2
  CHECK(!pc::decode(from_hex("02070000" "00ff"), &why).has_value());            // 255 servers
  // A reason this build does not know (a newer sender): the bye still counts.
  auto later = pc::decode(from_hex("02060005" "c8"), &why);
  CHECK(later.has_value() && later->session == 5 && later->reason == pc::EndReason::Unknown);
  // Every prefix of a valid message is invalid, never a crash.
  Message cand = msg(MessageType::Candidate);
  cand.candidate = {"candidate:1 1 udp 1 10.0.0.1 9 typ host", "0", 0, "ab"};
  Message ready = msg(MessageType::Ready);
  ready.epoch = 1;
  Message bye = msg(MessageType::Bye);
  for (const Message* m : {&cand, &ready, &bye}) {
    Bytes full = pc::encode(*m);
    for (size_t n = 0; n < full.size(); n++) CHECK(!pc::decode(full.data(), n).has_value());
  }
}

// ---- framing on a byte stream ---------------------------------------------------------------

TEST(frames_survive_any_split_of_the_stream) {
  Bytes a = {1, 2, 3}, b = {}, c(70000, 0x5a);
  Bytes stream;
  for (const Bytes* f : {&a, &b, &c}) {
    Bytes w = link::add_frame_header(*f);
    stream.insert(stream.end(), w.begin(), w.end());
  }
  CHECK_EQ(to_hex(stream.data(), 7), std::string("00000003010203"));  // length, then the bytes

  for (size_t chunk : {size_t(1), size_t(5), size_t(4096), stream.size()}) {
    link::FrameReader r;
    std::vector<Bytes> got;
    for (size_t off = 0; off < stream.size(); off += chunk) {
      size_t n = stream.size() - off < chunk ? stream.size() - off : chunk;
      CHECK(r.feed(stream.data() + off, n, [&](const Bytes& f) { got.push_back(f); }));
    }
    CHECK_EQ(got.size(), size_t(3));
    if (got.size() == 3) {
      CHECK(got[0] == a);
      CHECK(got[1].empty());
      CHECK(got[2] == c);
    }
  }
}

TEST(frames_with_an_absurd_length_break_the_stream) {
  link::FrameReader r;
  int frames = 0;
  Bytes bad = from_hex("7fffffff0102");  // 2 GB announced: refused from the header alone
  CHECK(!r.feed(bad.data(), bad.size(), [&](const Bytes&) { frames++; }));
  CHECK_EQ(frames, 0);
}

// ---- a whole call, split ----------------------------------------------------------------------

static pc::Configuration camera_config() {
  pc::Configuration c;
  c.media.push_back(pc::camera_video_capability());
  c.ice.loopback_only = true;
  return c;
}

// A viewer needs the mirror image of the camera: it receives the video.
static pc::Configuration viewer_config() {
  pc::Configuration c = camera_config();
  c.media[0].can_send = false;
  c.media[0].can_recv = true;
  c.media[0].rids.clear();
  return c;
}

// The layout of every test below — a "viewer" (a second streamer playing the
// browser) talks to the stand-in BridgeStreamer; across the link, the stand-in
// BridgeSignaling talks to the real camera:
//
//   viewer <-> BridgeStreamer <== link ==> BridgeSignaling <-> camera

TEST(split_call_over_an_in_process_link) {
  struct Holder {  // the loop must be constructed before the links that use it
    EventLoop loop;
    link::InProcessLink s{loop}, c{loop};
  } h;
  link::InProcessLink::pair(h.s, h.c);

  pc::BridgeStreamer bridge_streamer(h.s);
  pc::BridgeSignaling bridge_signaling(h.c);
  pc::LocalStreamer camera(h.loop, camera_config()), viewer(h.loop, viewer_config());
  viewer.on_message = [&](const Message& m) { bridge_streamer.handle(m); };
  bridge_streamer.on_message = [&](const Message& m) { viewer.handle(m); };
  pc::connect(bridge_signaling, camera);

  h.s.set_up(true);  // both ends up -> the streaming side says "ready"
  h.loop.add_timer(50, [&] { viewer.call(); });  // flow 1: the viewer offers
  h.loop.add_timer(800, [&] { h.loop.stop(); });
  h.loop.run();

  CHECK(bridge_streamer.streamer_ready());
  CHECK(camera.peer_connection() && camera.peer_connection()->ice_connection_state() == ice::State::Connected);
  CHECK(viewer.peer_connection() && viewer.peer_connection()->ice_connection_state() == ice::State::Connected);
}

TEST(split_offer_is_held_until_the_streamer_is_ready) {
  struct Holder {
    EventLoop loop;
    link::InProcessLink s{loop}, c{loop};
  } h;
  link::InProcessLink::pair(h.s, h.c);

  pc::BridgeStreamer bridge_streamer(h.s);
  pc::BridgeSignaling bridge_signaling(h.c);
  bridge_streamer.set_ice_servers({{"127.0.0.1", 9}}, ice::TransportPolicy::All);
  pc::LocalStreamer camera(h.loop, camera_config()), viewer(h.loop, viewer_config());
  viewer.on_message = [&](const Message& m) { bridge_streamer.handle(m); };
  bridge_streamer.on_message = [&](const Message& m) { viewer.handle(m); };
  std::vector<MessageType> to_camera;
  pc::connect(bridge_signaling, camera, [&](bool to_streamer, const Message& m) {
    if (to_streamer) to_camera.push_back(m.type);
  });
  int need_streamer = 0;
  bridge_streamer.on_need_streamer = [&] { need_streamer++; };

  // The viewer calls while the link is DOWN: the camera chip is "asleep".
  viewer.call();
  size_t held_at_150 = 0;
  h.loop.add_timer(150, [&] {
    held_at_150 = bridge_streamer.held();
    h.c.set_up(true);  // the streamer wakes up
  });
  h.loop.add_timer(900, [&] { h.loop.stop(); });
  h.loop.run();

  CHECK_EQ(need_streamer, 1);          // "wake the camera" was asked for exactly once
  CHECK(held_at_150 >= 2);             // the offer and at least one candidate waited
  CHECK_EQ(bridge_streamer.held(), size_t(0));
  // Order on arrival: ICE servers first, then the offer, then its candidates.
  CHECK(to_camera.size() >= 3);
  if (to_camera.size() >= 3) {
    CHECK(to_camera[0] == MessageType::IceServers);
    CHECK(to_camera[1] == MessageType::Offer);
    CHECK(to_camera[2] == MessageType::Candidate);
  }
  CHECK_EQ(camera.configuration().ice.stun_servers.size(), size_t(1));
  CHECK(camera.configuration().ice.loopback_only);  // only servers + policy are replaced
  CHECK(camera.peer_connection() && camera.peer_connection()->ice_connection_state() == ice::State::Connected);
}

TEST(split_bye_while_held_drops_the_session) {
  EventLoop loop;
  link::InProcessLink s(loop), c(loop);
  link::InProcessLink::pair(s, c);
  pc::BridgeStreamer bridge_streamer(s);
  auto in = [](MessageType t, pc::SessionId session) {
    Message m = msg(t);
    m.session = session;
    if (t == MessageType::Offer || t == MessageType::Answer) m.sdp = "v=0\r\n";
    return m;
  };
  bridge_streamer.handle(in(MessageType::Offer, 1));
  bridge_streamer.handle(in(MessageType::EndOfCandidates, 1));
  CHECK_EQ(bridge_streamer.held(), size_t(2));
  bridge_streamer.handle(in(MessageType::Answer, 9));  // no such session, held or running: not kept
  CHECK_EQ(bridge_streamer.held(), size_t(2));
  bridge_streamer.handle(in(MessageType::Offer, 1));   // a new attempt replaces the old one
  CHECK_EQ(bridge_streamer.held(), size_t(1));
  bridge_streamer.handle(in(MessageType::Bye, 1));     // the viewer gave up
  CHECK_EQ(bridge_streamer.held(), size_t(0));
  for (size_t i = 0; i < 100; i++) bridge_streamer.handle(in(MessageType::Candidate, 1));
  CHECK_EQ(bridge_streamer.held(), size_t(0));         // candidates of no session: not kept

  // Step 38: per session. Viewer 2's offer or bye never touches viewer 3's.
  bridge_streamer.handle(in(MessageType::Offer, 2));
  bridge_streamer.handle(in(MessageType::Offer, 3));
  bridge_streamer.handle(in(MessageType::Candidate, 3));
  bridge_streamer.handle(in(MessageType::Offer, 2));   // 2 starts over: 3 keeps its two
  CHECK_EQ(bridge_streamer.held(pc::SessionId(2)), size_t(1));
  CHECK_EQ(bridge_streamer.held(pc::SessionId(3)), size_t(2));
  bridge_streamer.handle(in(MessageType::Bye, 2));
  CHECK_EQ(bridge_streamer.held(), size_t(2));
  // Bounded, per session and in sessions.
  for (size_t i = 0; i < 100; i++) bridge_streamer.handle(in(MessageType::Candidate, 3));
  CHECK_EQ(bridge_streamer.held(pc::SessionId(3)), pc::BridgeStreamer::kMaxHeldPerSession);
  for (pc::SessionId id = 100; id < 140; id++) bridge_streamer.handle(in(MessageType::RequestOffer, id));
  CHECK(bridge_streamer.held() <= pc::BridgeStreamer::kMaxHeldSessions * pc::BridgeStreamer::kMaxHeldPerSession);
  size_t sessions_held = 0;
  for (pc::SessionId id = 100; id < 140; id++) sessions_held += bridge_streamer.held(id) > 0;
  CHECK_EQ(sessions_held + 1, pc::BridgeStreamer::kMaxHeldSessions);  // + session 3
}

// ---- the same call over real TCP, with the programs "started" in the wrong order -------------------

TEST(split_call_over_tcp_streamer_first_then_signaling) {
  EventLoop loop;
  link::TcpLink sig_link(loop), cam_link(loop);

  pc::BridgeStreamer bridge_streamer(sig_link);
  pc::BridgeSignaling bridge_signaling(cam_link);
  pc::LocalStreamer camera(loop, camera_config()), viewer(loop, viewer_config());
  viewer.on_message = [&](const Message& m) { bridge_streamer.handle(m); };
  bridge_streamer.on_message = [&](const Message& m) { viewer.handle(m); };
  pc::connect(bridge_signaling, camera);
  int ready_events = 0;
  bridge_streamer.on_ready = [&](bool r) { ready_events += r; };

  // Pick a free port, then free it again so the streamer's first attempts are refused.
  uint16_t port;
  {
    TcpListener probe;
    CHECK(probe.listen(0, "127.0.0.1"));
    port = probe.local_addr().port();
  }
  cam_link.connect(*SocketAddr::from_ipv4("127.0.0.1", port), /*retry_ms=*/40);
  CHECK(!cam_link.up());  // nobody listens yet

  loop.add_timer(120, [&] { CHECK(sig_link.listen(port)); });   // the signaling program starts late
  loop.add_timer(300, [&] { viewer.call(); });
  bool connected_before_drop = false;
  loop.add_timer(1000, [&] {
    connected_before_drop = camera.peer_connection() &&
                            camera.peer_connection()->ice_connection_state() == ice::State::Connected;
    cam_link.drop();  // the link breaks in the middle of the call ...
  });
  loop.add_timer(1400, [&] { loop.stop(); });
  loop.run();

  CHECK(connected_before_drop);
  // ... the call goes on (media never used the link), and the link came back by itself.
  CHECK(camera.peer_connection() && camera.peer_connection()->ice_connection_state() == ice::State::Connected);
  CHECK(cam_link.up() && sig_link.up());
  CHECK_EQ(ready_events, 2);  // "ready" was announced again after the reconnect
  CHECK(bridge_streamer.streamer_ready());
}
