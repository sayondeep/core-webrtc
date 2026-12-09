// The signaling part of a KVS master (Step R5a): what we send to the service,
// the viewer <-> session table, and a real offer answered by the real streamer.

#include <string>
#include <vector>

#include "core/base64.h"
#include "core/json.h"
#include "core/loop.h"
#include "kvs/master_signaling.h"
#include "kvs/messages.h"
#include "pc/local_streamer.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::kvs;

namespace {

// A text we would send, taken apart again: the envelope and its decoded payload.
struct Sent {
  std::string action, recipient, correlation;
  json::Value payload;
};

Sent take_apart(const std::string& text) {
  Sent s;
  auto v = json::parse(text);
  CHECK(v.has_value());
  if (!v) return s;
  s.action = v->str("action");
  s.recipient = v->str("recipientClientId");
  s.correlation = v->str("correlationId");
  auto raw = base64_decode(v->str("messagePayload"));
  CHECK(raw.has_value());
  if (raw) {
    auto p = json::parse(std::string(raw->begin(), raw->end()));
    CHECK(p.has_value());
    if (p) s.payload = *p;
  }
  return s;
}

Incoming offer_from(const std::string& viewer, const std::string& sdp = "v=0\r\n") {
  Incoming m;
  m.type = Incoming::Type::offer;
  m.sender = viewer;
  m.sdp = sdp;
  return m;
}

Incoming candidate_from(const std::string& viewer, const std::string& line) {
  Incoming m;
  m.type = Incoming::Type::candidate;
  m.sender = viewer;
  m.candidate = line;
  m.sdp_mid = "0";
  m.sdp_mline_index = 0;
  return m;
}

}  // namespace

TEST(kvs_outgoing_messages) {
  const Sent answer = take_apart(outgoing("SDP_ANSWER", "viewer-1", answer_payload("v=0\r\ns=-\r\n"), "answer-7"));
  CHECK_EQ(answer.action, std::string("SDP_ANSWER"));
  CHECK_EQ(answer.recipient, std::string("viewer-1"));
  CHECK_EQ(answer.correlation, std::string("answer-7"));
  CHECK_EQ(answer.payload.str("type"), std::string("answer"));
  CHECK_EQ(answer.payload.str("sdp"), std::string("v=0\r\ns=-\r\n"));  // CR LF survive the trip

  const std::string line = "candidate:1 1 udp 2130706431 192.168.0.115 50000 typ host";
  const std::string text = outgoing("ICE_CANDIDATE", "viewer-1", candidate_payload(line, "1", 1));
  CHECK(text.find("correlationId") == std::string::npos);  // none asked for, none sent
  const Sent candidate = take_apart(text);
  CHECK_EQ(candidate.payload.str("candidate"), line);
  CHECK_EQ(candidate.payload.str("sdpMid"), std::string("1"));
  CHECK_EQ(int(candidate.payload.get("sdpMLineIndex")->number), 1);

  // What we send, the service's parser on the other side would read (the same envelope shape).
  Incoming back;
  std::string error;
  CHECK(parse_incoming("{\"messageType\":\"ICE_CANDIDATE\",\"senderClientId\":\"cam\",\"messagePayload\":\"" +
                           base64_encode(reinterpret_cast<const uint8_t*>(candidate_payload(line, "1", 1).data()),
                                         candidate_payload(line, "1", 1).size()) +
                           "\"}",
                       &back, &error));
  CHECK_EQ(back.candidate, line);
  CHECK_EQ(back.sdp_mline_index, 1);
}

TEST(kvs_master_one_session_per_viewer_and_per_attempt) {
  MasterSignaling s;
  std::vector<pc::Message> to_streamer;
  std::vector<std::string> to_kvs;
  s.on_message = [&](const pc::Message& m) { to_streamer.push_back(m); };
  s.send_text = [&](const std::string& t) {
    to_kvs.push_back(t);
    return true;
  };

  // Two viewers: two sessions, numbered from 1 (0 is never handed out).
  s.handle(offer_from("alice", "v=0\r\na=alice\r\n"));
  s.handle(offer_from("bob"));
  CHECK_EQ(to_streamer.size(), size_t(2));
  CHECK(to_streamer[0].type == pc::MessageType::Offer);
  CHECK_EQ(to_streamer[0].session, pc::SessionId(1));
  CHECK_EQ(to_streamer[0].sdp, std::string("v=0\r\na=alice\r\n"));
  CHECK_EQ(to_streamer[1].session, pc::SessionId(2));
  CHECK_EQ(s.session_count(), size_t(2));

  // Candidates go to their viewer's session; "" is the end of candidates.
  s.handle(candidate_from("bob", "candidate:7 1 udp 1 10.0.0.2 4000 typ host"));
  s.handle(candidate_from("bob", ""));
  CHECK(to_streamer[2].type == pc::MessageType::Candidate);
  CHECK_EQ(to_streamer[2].session, pc::SessionId(2));
  CHECK_EQ(to_streamer[2].candidate.candidate, std::string("candidate:7 1 udp 1 10.0.0.2 4000 typ host"));
  CHECK(to_streamer[3].type == pc::MessageType::EndOfCandidates);
  // ... and from nobody we know, nowhere.
  s.handle(candidate_from("mallory", "candidate:9 1 udp 1 10.0.0.9 4000 typ host"));
  CHECK_EQ(to_streamer.size(), size_t(4));

  // The streamer's answer and candidate for session 1 go to alice, by name.
  pc::Message answer;
  answer.type = pc::MessageType::Answer;
  answer.session = 1;
  answer.sdp = "v=0\r\na=answer\r\n";
  s.send(answer);
  pc::Message cand;
  cand.type = pc::MessageType::Candidate;
  cand.session = 1;
  cand.candidate.candidate = "candidate:1 1 udp 2130706431 192.168.0.115 50000 typ host";
  cand.candidate.sdp_mid = "1";
  cand.candidate.sdp_mline_index = 1;
  s.send(cand);
  CHECK_EQ(to_kvs.size(), size_t(2));
  CHECK_EQ(take_apart(to_kvs[0]).action, std::string("SDP_ANSWER"));
  CHECK_EQ(take_apart(to_kvs[0]).recipient, std::string("alice"));
  CHECK_EQ(take_apart(to_kvs[0]).correlation, std::string("answer-1"));
  CHECK_EQ(take_apart(to_kvs[0]).payload.str("sdp"), std::string("v=0\r\na=answer\r\n"));
  CHECK_EQ(take_apart(to_kvs[1]).action, std::string("ICE_CANDIDATE"));
  CHECK_EQ(take_apart(to_kvs[1]).recipient, std::string("alice"));

  // alice tries again (the app re-sends its offer): the old attempt ends FIRST, as
  // "replaced", then a new session with a new number.
  s.handle(offer_from("alice"));
  CHECK_EQ(to_streamer.size(), size_t(6));
  CHECK(to_streamer[4].type == pc::MessageType::Bye);
  CHECK_EQ(to_streamer[4].session, pc::SessionId(1));
  CHECK(to_streamer[4].reason == pc::EndReason::Replaced);
  CHECK(to_streamer[5].type == pc::MessageType::Offer);
  CHECK_EQ(to_streamer[5].session, pc::SessionId(3));
  CHECK_EQ(s.viewer_of(1), std::string(""));
  CHECK_EQ(s.viewer_of(3), std::string("alice"));
  // A late message of the streamer for the old attempt reaches nobody.
  s.send(cand);
  CHECK_EQ(to_kvs.size(), size_t(2));

  // The streamer ends bob's session (it failed, or timed out): the row goes,
  // KVS hears nothing (it has no "bye"), and bob's late candidate is dropped.
  pc::Message bye;
  bye.type = pc::MessageType::Bye;
  bye.session = 2;
  bye.reason = pc::EndReason::SetupTimeout;
  s.send(bye);
  CHECK_EQ(s.session_count(), size_t(1));
  CHECK_EQ(to_kvs.size(), size_t(2));
  s.handle(candidate_from("bob", "candidate:8 1 udp 1 10.0.0.2 4001 typ host"));
  CHECK_EQ(to_streamer.size(), size_t(6));

  // The channel is down: the message is not sent, and nothing breaks.
  s.send_text = [](const std::string&) { return false; };
  answer.session = 3;
  s.send(answer);
  CHECK_EQ(s.session_count(), size_t(1));
}

// The two parts together, no network to the service: a browser's real offer
// (Chrome's, tests/data) arrives as a KVS message; the real streamer answers
// through the adapter with a KVS SDP_ANSWER and its ICE candidates.
TEST(kvs_master_a_real_offer_gets_an_answer_from_the_streamer) {
  EventLoop loop;
  pc::Configuration config;
  config.media.push_back(pc::camera_video_capability());
  config.ice.loopback_only = true;
  pc::LocalStreamer streamer(loop, config);

  MasterSignaling signaling;
  std::vector<Sent> sent;
  signaling.send_text = [&](const std::string& t) {
    sent.push_back(take_apart(t));
    return true;
  };
  pc::connect(signaling, streamer);  // TOGETHER, as in pc/parts.h (the camera puts a thread hop here)

  // Chrome recorded this offer while SENDING video; a viewer's offer wants to receive it.
  std::string offer = test_data("chrome_offer.sdp");
  for (size_t at; (at = offer.find("a=sendonly")) != std::string::npos;) offer.replace(at, 10, "a=recvonly");
  signaling.handle(offer_from("a8f1e1ce-49e6-4490-9232-49222066e75a", offer));
  loop.add_timer(300, [&] { loop.stop(); });
  loop.run();

  CHECK(sent.size() >= 2);  // the answer, and at least one candidate
  if (sent.size() < 2) return;
  CHECK_EQ(sent[0].action, std::string("SDP_ANSWER"));
  CHECK_EQ(sent[0].recipient, std::string("a8f1e1ce-49e6-4490-9232-49222066e75a"));
  const std::string sdp = sent[0].payload.str("sdp");
  CHECK(sdp.find("a=sendonly") != std::string::npos);     // the camera sends video
  CHECK(sdp.find("H264/90000") != std::string::npos);
  CHECK(sdp.find("a=fingerprint:sha-256") != std::string::npos);
  CHECK(sdp.find("a=setup:") != std::string::npos);
  bool candidate_seen = false;
  for (size_t i = 1; i < sent.size(); i++) {
    if (sent[i].action != "ICE_CANDIDATE") continue;
    candidate_seen = true;
    CHECK_EQ(sent[i].recipient, std::string("a8f1e1ce-49e6-4490-9232-49222066e75a"));
    CHECK_EQ(sent[i].payload.str("candidate").substr(0, 10), std::string("candidate:"));
  }
  CHECK(candidate_seen);
  CHECK_EQ(streamer.session_count(), size_t(1));
}

// Measured on the P4 (Step R5c): the RainMaker CLI's viewer trickled 5 of its 6
// candidates 10-40 ms AHEAD of its offer. Dropped, the session saw only a relay
// candidate and never connected. Held, they reach the session right after it.
TEST(kvs_master_candidates_that_come_before_the_offer) {
  MasterSignaling s;
  std::vector<pc::Message> to_streamer;
  s.on_message = [&](const pc::Message& m) { to_streamer.push_back(m); };

  s.handle(candidate_from("viewer", "candidate:1 1 udp 2130706431 192.168.0.136 58200 typ host"), 1000);
  s.handle(candidate_from("viewer", "candidate:2 1 udp 1694498815 203.0.113.9 63000 typ srflx raddr 0.0.0.0 rport 0"), 1010);
  CHECK(to_streamer.empty());  // nothing to deliver them to yet
  CHECK_EQ(s.held_candidates(), size_t(2));

  s.handle(offer_from("viewer"), 1040);
  CHECK_EQ(to_streamer.size(), size_t(3));  // the offer first, then its candidates, in the order they came
  CHECK(to_streamer[0].type == pc::MessageType::Offer);
  CHECK(to_streamer[1].type == pc::MessageType::Candidate);
  CHECK_EQ(to_streamer[1].session, to_streamer[0].session);
  CHECK_EQ(to_streamer[1].candidate.candidate, std::string("candidate:1 1 udp 2130706431 192.168.0.136 58200 typ host"));
  CHECK_EQ(to_streamer[2].candidate.candidate.substr(0, 11), std::string("candidate:2"));
  CHECK_EQ(s.held_candidates(), size_t(0));

  // A viewer whose offer never comes: its candidates go after kHoldMs.
  s.handle(candidate_from("ghost", "candidate:9 1 udp 1 10.0.0.9 4000 typ host"), 2000);
  CHECK_EQ(s.held_candidates(), size_t(1));
  s.handle(candidate_from("viewer", "candidate:3 1 udp 1 10.0.0.3 4000 typ host"), 2000 + MasterSignaling::kHoldMs + 1);
  CHECK_EQ(s.held_candidates(), size_t(0));  // the ghost's are gone; the viewer's went to its session
  CHECK_EQ(to_streamer.size(), size_t(4));

  // Bounded: a stranger cannot fill memory.
  for (int i = 0; i < 40; i++) s.handle(candidate_from("flood", "candidate:5 1 udp 1 10.0.0.5 4000 typ host"), 3000);
  CHECK_EQ(s.held_candidates(), MasterSignaling::kMaxHeldPerViewer);
  for (int v = 0; v < 20; v++) s.handle(candidate_from("v" + std::to_string(v), "candidate:6 1 udp 1 10.0.0.6 4000 typ host"), 3000);
  CHECK(s.held_candidates() <= MasterSignaling::kMaxHeldPerViewer + MasterSignaling::kMaxHeldViewers);
}
