// Step 17a: the PeerConnection API, the two parts (signaling / streamer) and
// the JSON form of the messages. Everything runs on 127.0.0.1 in one process.

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "harness/ws_signaling.h"
#include "pc/local_streamer.h"
#include "pc/parts.h"
#include "pc/peer_connection.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using pc::Message;
using pc::MessageType;
using pc::PeerConnection;
using pc::SdpType;
using pc::SignalingState;

// A camera (sends H.264) and a viewer (receives it), both on loopback, no STUN.
static pc::Configuration camera_config() {
  pc::Configuration c;
  c.media.push_back(pc::camera_video_capability());
  c.ice.loopback_only = true;
  return c;
}
static pc::Configuration viewer_config() {
  pc::Configuration c = camera_config();
  c.media[0].can_send = false;
  c.media[0].can_recv = true;
  c.media[0].rids.clear();
  return c;
}

// ---- messages as JSON (the WebSocket harness) ------------------------------------------------

TEST(pc_message_json_roundtrip) {
  Message offer;
  offer.type = MessageType::Offer;
  offer.sdp = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\n";
  CHECK_EQ(harness::to_json(offer), std::string("{\"type\":\"offer\",\"sdp\":\"v=0\\r\\no=- 1 1 IN IP4 0.0.0.0\\r\\n\"}"));
  auto back = harness::from_json(harness::to_json(offer));
  CHECK(back.has_value() && back->type == MessageType::Offer);
  CHECK_EQ(back->sdp, offer.sdp);

  Message cand;
  cand.type = MessageType::Candidate;
  cand.candidate = {"candidate:1 1 udp 2130706431 192.168.0.105 50000 typ host", "0", 0, "abcd"};
  back = harness::from_json(harness::to_json(cand));
  CHECK(back.has_value() && back->type == MessageType::Candidate);
  CHECK_EQ(back->candidate.candidate, cand.candidate.candidate);
  CHECK_EQ(back->candidate.sdp_mid, std::string("0"));
  CHECK_EQ(back->candidate.username_fragment, std::string("abcd"));

  for (MessageType t : {MessageType::EndOfCandidates, MessageType::RequestOffer, MessageType::Bye}) {
    Message m;
    m.type = t;
    back = harness::from_json(harness::to_json(m));
    CHECK(back.has_value() && back->type == t);
  }
}

TEST(pc_message_json_from_a_browser_and_garbage) {
  // What Chrome's RTCIceCandidate.toJSON() looks like inside our envelope.
  auto m = harness::from_json(
      "{\"type\":\"candidate\",\"candidate\":{\"candidate\":\"candidate:1 1 udp 2113937151 x.local 59993 typ host\","
      "\"sdpMid\":\"0\",\"sdpMLineIndex\":0,\"usernameFragment\":\"BlvS\"}}");
  CHECK(m.has_value() && m->type == MessageType::Candidate);
  // End of candidates: null, or an empty candidate string.
  m = harness::from_json("{\"type\":\"candidate\",\"candidate\":null}");
  CHECK(m.has_value() && m->type == MessageType::EndOfCandidates);
  m = harness::from_json("{\"type\":\"candidate\",\"candidate\":{\"candidate\":\"\",\"sdpMid\":\"0\"}}");
  CHECK(m.has_value() && m->type == MessageType::EndOfCandidates);

  std::string why;
  CHECK(!harness::from_json("not json", &why).has_value());
  CHECK(!harness::from_json("[1,2]", &why).has_value());
  CHECK(!harness::from_json("{\"type\":\"offer\"}", &why).has_value());  // no sdp
  CHECK(!harness::from_json("{\"type\":\"reboot\"}", &why).has_value());
  CHECK_EQ(why, std::string("unknown message type"));
  CHECK(!harness::from_json("{\"type\":\"candidate\",\"candidate\":7}", &why).has_value());
}

// ---- the PeerConnection API, driven by hand as a web page would -------------------------------------

TEST(pc_offer_answer_and_ice_with_browser_style_calls) {
  EventLoop loop;
  PeerConnection camera(loop, camera_config()), viewer(loop, viewer_config());
  // "Signaling" here is two lambdas: each side's candidates go straight to the other.
  camera.on_ice_candidate = [&](const pc::IceCandidate& c) { CHECK(viewer.add_ice_candidate(c)); };
  viewer.on_ice_candidate = [&](const pc::IceCandidate& c) { CHECK(camera.add_ice_candidate(c)); };
  int gathering_done = 0;
  camera.on_ice_gathering_complete = [&] { gathering_done++; };
  viewer.on_ice_gathering_complete = [&] { gathering_done++; };

  // The viewer offers (flow 1).
  std::string error;
  auto offer = viewer.create_offer(&error);
  CHECK(offer.has_value());
  CHECK(viewer.set_local_description(*offer, &error));
  CHECK(viewer.signaling_state() == SignalingState::HaveLocalOffer);

  CHECK(camera.set_remote_description(*offer, &error));
  CHECK(camera.signaling_state() == SignalingState::HaveRemoteOffer);
  auto answer = camera.create_answer(&error);
  CHECK(answer.has_value());
  CHECK(answer->sdp.find("a=sendonly") != std::string::npos);  // mirrors the viewer's recvonly
  CHECK(camera.set_local_description(*answer, &error));
  CHECK(camera.signaling_state() == SignalingState::Stable);

  CHECK(viewer.set_remote_description(*answer, &error));
  CHECK(viewer.signaling_state() == SignalingState::Stable);

  loop.add_timer(600, [&] { loop.stop(); });
  loop.run();
  CHECK(camera.ice_connection_state() == ice::State::Connected);
  CHECK(viewer.ice_connection_state() == ice::State::Connected);
  CHECK(viewer.ice_agent()->role() == ice::Role::Controlling);  // the offerer
  CHECK(camera.ice_agent()->role() == ice::Role::Controlled);
  CHECK_EQ(gathering_done, 2);
}

// SmartThings-style: the viewer gathers FIRST and puts its candidates inside
// the offer (RFC 8839 §5.1); it never trickles. The camera must take them
// from the description, or neither side has an address to check.
TEST(pc_candidates_inside_the_remote_offer_are_used) {
  EventLoop loop;
  PeerConnection camera(loop, camera_config()), viewer(loop, viewer_config());
  std::vector<pc::IceCandidate> viewers;  // collected, NOT trickled to the camera
  viewer.on_ice_candidate = [&](const pc::IceCandidate& c) { viewers.push_back(c); };
  // And the camera's candidates never reach the viewer either (the provider
  // manager held them back, waiting for the controller's): only the camera,
  // from the offer's candidates, can start the checks.
  camera.on_ice_candidate = [](const pc::IceCandidate&) {};
  std::vector<std::string> logs;
  camera.on_log = [&](const std::string& l) { logs.push_back(l); };

  std::string error;
  auto offer = viewer.create_offer(&error);
  CHECK(offer.has_value());
  CHECK(viewer.set_local_description(*offer, &error));
  loop.add_timer(100, [&] { loop.stop(); });  // let the viewer gather
  loop.run();
  CHECK(!viewers.empty());

  // The candidates go into every media section of the offer (each m-section
  // ends where the next "m=" begins, the last one at the end).
  std::string lines;
  for (const auto& c : viewers) lines += "a=" + c.candidate + "\r\n";
  std::string sdp;
  bool in_media = false;
  size_t start = 0;
  while (start < offer->sdp.size()) {
    size_t end = offer->sdp.find("\r\n", start);
    std::string line = offer->sdp.substr(start, end - start);
    start = end == std::string::npos ? offer->sdp.size() : end + 2;
    if (line.rfind("m=", 0) == 0) {
      if (in_media) sdp += lines;  // close the section before
      in_media = true;
    }
    sdp += line + "\r\n";
  }
  sdp += lines;  // the last section
  pc::SessionDescription with_candidates{SdpType::Offer, sdp};

  CHECK(camera.set_remote_description(with_candidates, &error));
  auto answer = camera.create_answer(&error);
  CHECK(answer.has_value());
  CHECK(camera.set_local_description(*answer, &error));
  CHECK(viewer.set_remote_description(*answer, &error));

  loop.add_timer(800, [&] { loop.stop(); });
  loop.run();
  CHECK(camera.ice_connection_state() == ice::State::Connected);
  CHECK(viewer.ice_connection_state() == ice::State::Connected);
  int taken = 0;  // each viewer candidate once, however many sections repeat it
  for (const auto& l : logs) taken += l.find("candidate in the remote description: ") != std::string::npos;
  CHECK_EQ(taken, int(viewers.size()));
}

// The camera rejects the first section (Chrome offers audio first; this
// camera has none). Its candidates must name the bundle's section in use
// (video, mid 1, m-line 1), not the rejected one (mid 0, port 0).
TEST(pc_candidates_name_the_bundled_section_not_a_rejected_first_one) {
  EventLoop loop;
  PeerConnection camera(loop, camera_config());
  std::vector<pc::IceCandidate> got;
  camera.on_ice_candidate = [&](const pc::IceCandidate& c) { got.push_back(c); };
  std::string error;
  CHECK(camera.set_remote_description({SdpType::Offer, test_data("chrome_offer.sdp")}, &error));
  auto answer = camera.create_answer(&error);
  CHECK(answer.has_value());
  CHECK(answer->sdp.find("m=audio 0 ") != std::string::npos);  // audio rejected
  CHECK(answer->sdp.find("a=group:BUNDLE 1") != std::string::npos);
  CHECK(camera.set_local_description(*answer, &error));
  loop.add_timer(100, [&] { loop.stop(); });
  loop.run();
  CHECK(!got.empty());
  for (const auto& c : got) {
    CHECK_EQ(c.sdp_mid, std::string("1"));
    CHECK_EQ(c.sdp_mline_index, 1);
  }
}

TEST(pc_calls_in_the_wrong_order_are_refused) {
  EventLoop loop;
  PeerConnection pc(loop, camera_config());
  std::string error;
  CHECK(!pc.create_answer(&error).has_value());  // nothing to answer
  CHECK(!pc.set_remote_description({SdpType::Answer, "v=0\r\n"}, &error));  // invalid SDP / no offer out
  CHECK(!pc.set_remote_description({SdpType::Offer, "hello"}, &error));
  CHECK(error.compare(0, 11, "invalid SDP") == 0);
  CHECK(!pc.add_ice_candidate({"candidate:1 1 udp 1 127.0.0.1 9 typ host", "0", 0, ""}, &error));  // no remote description

  auto offer = pc.create_offer(&error);
  CHECK(offer.has_value());
  pc::SessionDescription edited = *offer;
  edited.sdp += "a=x-extra:1\r\n";
  CHECK(!pc.set_local_description(edited, &error));  // not what create_offer returned
  CHECK(pc.set_local_description(*offer, &error));
  CHECK(!pc.create_offer(&error).has_value());  // one offer at a time
  CHECK(pc.signaling_state() == SignalingState::HaveLocalOffer);
  pc.close();
  CHECK(pc.signaling_state() == SignalingState::Closed);
}

// ---- the two parts ----------------------------------------------------------------------------------

// Two streamers wired back to back: whatever one wants to tell "the viewer"
// is handed to the other. `seen` records the messages of the camera side.
struct Call {
  EventLoop loop;
  pc::LocalStreamer camera{loop, camera_config()}, viewer{loop, viewer_config()};
  std::vector<MessageType> from_camera, from_viewer;
  Call() {
    camera.on_message = [this](const Message& m) {
      from_camera.push_back(m.type);
      viewer.handle(m);
    };
    viewer.on_message = [this](const Message& m) {
      from_viewer.push_back(m.type);
      camera.handle(m);
    };
  }
  void run(int ms = 600) {
    loop.add_timer(ms, [this] { loop.stop(); });
    loop.run();
  }
  bool connected() const {
    return camera.peer_connection() && viewer.peer_connection() &&
           camera.peer_connection()->ice_connection_state() == ice::State::Connected &&
           viewer.peer_connection()->ice_connection_state() == ice::State::Connected;
  }
};

TEST(parts_flow_1_the_viewer_offers) {
  Call c;
  c.viewer.call();
  c.run();
  CHECK(c.connected());
  // Order matters: the SDP first, candidates behind it, then the end marker.
  CHECK(c.from_viewer.size() >= 3 && c.from_viewer[0] == MessageType::Offer);
  CHECK(c.from_camera.size() >= 3 && c.from_camera[0] == MessageType::Answer);
  CHECK(c.from_camera[1] == MessageType::Candidate);
  CHECK(c.from_camera.back() == MessageType::EndOfCandidates);
}

TEST(parts_flow_2_the_camera_offers_on_request) {
  Call c;
  Message req;
  req.type = MessageType::RequestOffer;
  c.camera.handle(req);
  c.run();
  CHECK(c.connected());
  CHECK(c.from_camera[0] == MessageType::Offer);
  CHECK(c.from_viewer[0] == MessageType::Answer);
  CHECK(c.camera.peer_connection()->ice_agent()->role() == ice::Role::Controlling);
}

TEST(parts_bye_ends_the_session_and_a_new_offer_starts_a_fresh_one) {
  Call c;
  c.camera.call();  // flow 3: the camera starts on its own
  c.run(400);
  CHECK(c.connected());
  Message bye;
  bye.type = MessageType::Bye;
  c.camera.handle(bye);
  CHECK(c.camera.peer_connection() == nullptr);
  // Messages for a session that no longer exists are ignored, not fatal.
  Message stray;
  stray.type = MessageType::Answer;
  stray.sdp = "v=0\r\n";
  c.camera.handle(stray);
  c.camera.call();
  c.run(400);
  CHECK(c.connected());
}

// connect(): the "together" wiring, with a signaling part that just records.
struct RecordingSignaling : pc::Signaling {
  std::vector<Message> sent;
  void send(const Message& m) override { sent.push_back(m); }
};

TEST(parts_connect_wires_signaling_and_streamer) {
  EventLoop loop;
  RecordingSignaling signaling;
  pc::LocalStreamer streamer(loop, camera_config());
  int tapped_in = 0, tapped_out = 0;
  pc::connect(signaling, streamer, [&](bool to_streamer, const Message&) { (to_streamer ? tapped_in : tapped_out)++; });

  Message req;
  req.type = MessageType::RequestOffer;
  signaling.on_message(req);  // "the viewer asked for an offer"
  loop.add_timer(200, [&] { loop.stop(); });
  loop.run();

  CHECK_EQ(tapped_in, 1);
  CHECK(signaling.sent.size() >= 3);
  CHECK_EQ(int(signaling.sent.size()), tapped_out);
  if (signaling.sent.size() < 3) return;
  CHECK(signaling.sent[0].type == MessageType::Offer);
  CHECK(signaling.sent[0].sdp.find("a=sendonly") != std::string::npos);
  CHECK(signaling.sent[1].type == MessageType::Candidate);
  CHECK_EQ(signaling.sent[1].candidate.sdp_mid, std::string("0"));
  CHECK(signaling.sent.back().type == MessageType::EndOfCandidates);
}
