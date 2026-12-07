// Step 31 — sending video: the pacer's rules, the negotiated send parameters,
// and the whole path in one process:
//
//   FileSource -> FrameBus -> LocalStreamer [VideoSender -> Pacer -> SRTP -> ICE]
//        ~~ loopback UDP ~~>  viewer PeerConnection [ICE -> SRTP] -> depacketizer
//
// The viewer is a plain PeerConnection standing in for Chrome (which the
// desktop check in webrtc.md does with the real browser).

#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "h264/access_unit.h"
#include "media/file_source.h"
#include "media/frame_bus.h"
#include "pc/local_streamer.h"
#include "pc/peer_connection.h"
#include "platform/platform.h"
#include "rtp/h264_depacketizer.h"
#include "rtp/pacer.h"
#include "rtp/rtp.h"
#include "sdp/negotiate.h"
#include "test.h"
#include "test_data.h"

using namespace wr;

namespace {

Bytes file(const char* name) {
  std::string s = test_data(name);
  return Bytes(s.begin(), s.end());
}

// Runs a loop until `done` or the fail-safe.
void run_until(EventLoop& loop, std::function<bool()> done, int64_t max_ms) {
  std::function<void()> check = [&] {
    if (done()) return loop.stop();
    loop.add_timer(2, check);
  };
  loop.add_timer(2, check);
  loop.add_timer(max_ms, [&] { loop.stop(); });
  loop.run();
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

}  // namespace

TEST(pacer_spreads_a_burst_at_its_rate_in_order) {
  // 100 packets of 1200 bytes at 4.8 Mbit/s = 600 bytes per ms: ~200 ms.
  EventLoop loop;
  std::vector<int> order;
  int64_t first = 0, last = 0;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 4'800'000;
  rtp::Pacer p(loop, cfg, [&](const uint8_t* d, size_t, bool) {
    int64_t now = platform::now_ms();
    if (order.empty()) first = now;
    last = now;
    order.push_back(d[0] | d[1] << 8);
    return true;
  });
  Bytes pkt(1200, 0);
  for (int i = 0; i < 100; i++) {
    pkt[0] = uint8_t(i), pkt[1] = uint8_t(i >> 8);
    p.enqueue(pkt.data(), pkt.size());  // all at once, like a keyframe
  }
  CHECK(order.size() < 10);  // only the first interval's worth left at once
  run_until(loop, [&] { return order.size() == 100; }, 3000);
  CHECK_EQ(order.size(), size_t(100));
  bool in_order = true;
  for (size_t i = 0; i < order.size(); i++) in_order = in_order && order[i] == int(i);
  CHECK(in_order);
  int64_t took = last - first;
  CHECK(took >= 170 && took < 400);  // ~195 ms (timers fire a little late, never early)
  // 600 bytes/ms x 5 ms = 3000 bytes: 3 packets per interval, one may overdraw.
  CHECK(p.max_burst() <= 4);
  CHECK(p.max_wait_ms() >= 170);
  CHECK_EQ(p.dropped(), uint64_t(0));
}

// Step 39: two viewers' pacers in one group share ONE budget and take turns.
TEST(pacer_group_shares_one_rate_and_the_viewers_take_turns) {
  // 2 x 60 packets of 1200 bytes, all at once (one keyframe for each viewer),
  // through ONE budget of 4.8 Mbit/s = 600 bytes per ms: 144 kB in ~240 ms.
  // Two separate pacers at 4.8 Mbit/s would need only ~120 ms: twice the rate.
  EventLoop loop;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 4'800'000;
  rtp::PacerGroup group(loop, cfg);
  std::string order;  // who sent, in sending order: "ABAB..."
  int64_t first = 0, last = 0;
  auto sink = [&](char who) {
    return [&, who](const uint8_t*, size_t, bool) {
      int64_t now = platform::now_ms();
      if (order.empty()) first = now;
      last = now;
      order += who;
      return true;
    };
  };
  rtp::Pacer a(group, sink('A'));
  rtp::Pacer b(group, sink('B'));
  CHECK_EQ(group.members(), size_t(2));
  CHECK_EQ(b.rate(), uint32_t(4'800'000));  // a member reports the group's rate
  Bytes pkt(1200, 0);
  for (int i = 0; i < 60; i++) a.enqueue(pkt.data(), pkt.size());  // A's keyframe first,
  for (int i = 0; i < 60; i++) b.enqueue(pkt.data(), pkt.size());  // then B's, as the bus hands them out
  CHECK(order.size() < 10);  // one interval's worth for BOTH together
  // Both queues count: what is waiting now takes ~240 ms to leave.
  CHECK(b.drain_ms() > 200 && b.drain_ms() < 260);
  run_until(loop, [&] { return order.size() == 120; }, 3000);
  CHECK_EQ(order.size(), size_t(120));
  // Turns, not "all of A, then all of B": B starts right away.
  CHECK(order.substr(0, 20).find('B') != std::string::npos);
  bool alternating = true;  // while both have packets, strictly A, B, A, B ...
  for (size_t i = 20; i < 100; i++) alternating = alternating && order[i] != order[i + 1];
  CHECK(alternating);
  int64_t took = last - first;
  CHECK(took >= 210 && took < 450);  // ~235 ms: one budget, not two
  CHECK(group.max_burst() <= 4);     // 3000 bytes per 5 ms interval: 2-3 packets, one may overdraw
}

TEST(pacer_group_keeps_going_when_a_viewer_leaves_mid_burst) {
  EventLoop loop;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 4'800'000;
  rtp::PacerGroup group(loop, cfg);
  int sent_b = 0;
  auto a = std::make_unique<rtp::Pacer>(group, [](const uint8_t*, size_t, bool) { return true; });
  rtp::Pacer b(group, [&](const uint8_t*, size_t, bool) { return ++sent_b, true; });
  Bytes pkt(1200, 0);
  for (int i = 0; i < 60; i++) a->enqueue(pkt.data(), pkt.size());
  for (int i = 0; i < 60; i++) b.enqueue(pkt.data(), pkt.size());
  run_until(loop, [] { return false; }, 30);
  a.reset();  // viewer A hangs up: its queue goes with it, the group goes on
  CHECK_EQ(group.members(), size_t(1));
  run_until(loop, [&] { return sent_b == 60; }, 2000);
  CHECK_EQ(sent_b, 60);
  CHECK_EQ(group.queued_bytes(), size_t(0));
}

TEST(pacer_group_destroyed_first_lets_its_pacers_go) {
  EventLoop loop;
  int sent = 0;
  auto group = std::make_unique<rtp::PacerGroup>(loop, rtp::Pacer::Config{});
  rtp::Pacer p(*group, [&](const uint8_t*, size_t, bool) { return ++sent, true; });
  group.reset();  // must not leave p pointing at it (p's destructor would call back)
  CHECK(sent == 0);
}

// Step 39: "No buffer space" = the link is full for a moment. The pacer keeps
// the packet and tries it again next round: nothing lost, order kept.
TEST(pacer_backs_off_while_the_link_is_busy_and_loses_nothing) {
  EventLoop loop;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 4'800'000;
  const int64_t busy_until = platform::now_ms() + 40;  // the Wi-Fi chip's queue is full for 40 ms
  std::vector<int> order;
  int refused = 0;
  rtp::Pacer p(loop, cfg, [&](const uint8_t* d, size_t, bool) -> rtp::Pacer::Outcome {
    if (platform::now_ms() < busy_until) return ++refused, rtp::Pacer::Outcome::busy();
    order.push_back(d[0]);
    return true;
  });
  Bytes pkt(1200, 0);
  for (int i = 0; i < 50; i++) {
    pkt[0] = uint8_t(i);
    p.enqueue(pkt.data(), pkt.size());
  }
  run_until(loop, [&] { return order.size() == 50; }, 3000);
  CHECK_EQ(order.size(), size_t(50));  // every packet, none lost
  bool in_order = true;
  for (size_t i = 0; i < order.size(); i++) in_order = in_order && order[i] == int(i);
  CHECK(in_order);
  CHECK(refused >= 5);                     // one try per 5 ms round while busy...
  CHECK(refused <= 12);                    // ...not the whole queue each round
  CHECK_EQ(p.busy(), uint64_t(refused));
  CHECK_EQ(p.dropped(), uint64_t(0));
  CHECK_EQ(p.sent(), uint64_t(50));
}

TEST(pacer_drops_what_waited_too_long_when_the_link_stays_busy) {
  EventLoop loop;
  rtp::Pacer::Config cfg;
  cfg.max_busy_wait_ms = 100;
  int sent = 0;
  bool busy = true;
  rtp::Pacer p(loop, cfg, [&](const uint8_t*, size_t, bool) -> rtp::Pacer::Outcome {
    if (busy) return rtp::Pacer::Outcome::busy();
    return ++sent, true;
  });
  Bytes pkt(1200, 0);
  for (int i = 0; i < 3; i++) p.enqueue(pkt.data(), pkt.size());
  run_until(loop, [&] { return p.dropped() >= 3; }, 1000);
  CHECK_EQ(p.dropped(), uint64_t(3));  // too late to be worth sending
  CHECK_EQ(p.queued_packets(), size_t(0));
  busy = false;
  p.enqueue(pkt.data(), pkt.size());   // the link is back: straight out
  CHECK_EQ(sent, 1);
}

TEST(pacer_group_over_a_busy_link_keeps_turns_and_loses_nothing) {
  EventLoop loop;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 4'800'000;
  cfg.max_busy_wait_ms = 5000;  // this test is about turns, not about age (60 packets take ~1 s here)
  cfg.max_delay_ms = 5000;
  rtp::PacerGroup group(loop, cfg);
  // A link that takes only one packet in three: the shared queue to the C5.
  int tries = 0, a_sent = 0, b_sent = 0;
  auto link = [&](int& count) {
    return [&](const uint8_t*, size_t, bool) -> rtp::Pacer::Outcome {
      if (++tries % 3 != 0) return rtp::Pacer::Outcome::busy();
      return ++count, true;
    };
  };
  rtp::Pacer a(group, link(a_sent));
  rtp::Pacer b(group, link(b_sent));
  Bytes pkt(1200, 0);
  for (int i = 0; i < 30; i++) a.enqueue(pkt.data(), pkt.size());
  for (int i = 0; i < 30; i++) b.enqueue(pkt.data(), pkt.size());
  run_until(loop, [&] { return a_sent + b_sent == 60; }, 5000);
  CHECK_EQ(a_sent, 30);
  CHECK_EQ(b_sent, 30);
  CHECK_EQ(a.dropped() + b.dropped(), uint64_t(0));
  CHECK(a.busy() > 0 && b.busy() > 0);  // a refused member keeps its turn: both meet the busy link
}

// Step 39b: whatever kept it (here a rate far too low), a packet older than
// max_delay_ms is not sent: dropped, so the delay can never grow to seconds.
TEST(pacer_never_sends_a_packet_older_than_max_delay_ms) {
  EventLoop loop;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 96'000;      // 12 bytes per ms: one 1200-byte packet per 100 ms
  cfg.max_queue_ms = 60'000;  // no catch-up: this test is about the delay bound
  cfg.max_delay_ms = 300;
  int sent = 0;
  rtp::Pacer p(loop, cfg, [&](const uint8_t*, size_t, bool) { return ++sent, true; });
  Bytes pkt(1200, 0);
  for (int i = 0; i < 20; i++) p.enqueue(pkt.data(), pkt.size());
  run_until(loop, [&] { return p.queued_packets() == 0; }, 3000);
  CHECK(sent >= 3 && sent <= 6);   // ~300 ms worth at 1 packet / 100 ms (+ the first interval)
  CHECK_EQ(uint64_t(sent) + p.dropped(), uint64_t(20));
  CHECK(p.max_wait_ms() <= 320);   // nothing that left had waited much longer than 300 ms
}

// Step 39b: a busy loop runs the pacer's 5 ms timer late. A pacer that is
// behind must still reach its rate (the late time is owed), or it falls to
// a fraction of it and its queue grows with the link idle.
TEST(pacer_keeps_its_rate_when_the_loop_runs_its_timer_late) {
  EventLoop loop;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 9'600'000;  // 1200 bytes per ms: one packet per ms
  cfg.max_queue_ms = 60'000;  // no catch-up, no delay cap: only the budget counts
  cfg.max_delay_ms = 60'000;
  int sent = 0;
  int64_t first = 0, last = 0;
  rtp::Pacer p(loop, cfg, [&](const uint8_t*, size_t, bool) {
    int64_t now = platform::now_ms();
    if (!sent) first = now;
    last = now;
    return ++sent, true;
  });
  // Other work on the same loop: 8 ms busy out of every 10 (frames to
  // packetize, SRTP for three viewers), so the pacer's rounds come ~10 ms apart.
  std::function<void()> work = [&] {
    int64_t until = platform::now_ms() + 8;
    while (platform::now_ms() < until) {
    }
    if (sent < 200) loop.add_timer(2, work);
  };
  loop.add_timer(0, work);
  Bytes pkt(1200, 0);
  for (int i = 0; i < 200; i++) p.enqueue(pkt.data(), pkt.size());
  run_until(loop, [&] { return sent == 200; }, 5000);
  CHECK_EQ(sent, 200);
  int64_t took = last - first;
  // At the full rate: ~200 ms. With one interval per (late) round it took
  // ~400 ms: half the rate.
  CHECK(took < 300);
}

TEST(pacer_off_sends_everything_at_once) {
  EventLoop loop;
  int sent = 0;
  rtp::Pacer::Config cfg;
  cfg.enabled = false;
  rtp::Pacer p(loop, cfg, [&](const uint8_t*, size_t, bool) { return ++sent, true; });
  Bytes pkt(1200, 0);
  for (int i = 0; i < 80; i++) p.enqueue(pkt.data(), pkt.size());
  CHECK_EQ(sent, 80);           // no loop needed: gone before enqueue returns
  CHECK_EQ(p.max_burst(), size_t(80));  // the burst a keyframe makes without pacing
}

TEST(pacer_never_holds_a_packet_longer_than_max_queue_ms) {
  // A rate far too low for the queue (100 kbit/s for 120 kB would take 10 s):
  // the pacer speeds up so the oldest packet leaves within max_queue_ms.
  EventLoop loop;
  int sent = 0;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 100'000;
  cfg.max_queue_ms = 300;
  rtp::Pacer p(loop, cfg, [&](const uint8_t*, size_t, bool) { return ++sent, true; });
  Bytes pkt(1200, 0);
  for (int i = 0; i < 100; i++) p.enqueue(pkt.data(), pkt.size());
  int64_t t0 = platform::now_ms();
  run_until(loop, [&] { return sent == 100; }, 3000);
  CHECK_EQ(sent, 100);
  CHECK(platform::now_ms() - t0 < 600);
  CHECK(p.max_wait_ms() <= 400);
}

TEST(pacer_drops_when_its_queue_is_full_and_an_idle_pacer_sends_at_once) {
  EventLoop loop;
  int sent = 0;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 1'000'000;
  cfg.max_queue_bytes = 10 * 1200;
  rtp::Pacer p(loop, cfg, [&](const uint8_t*, size_t, bool) { return ++sent, true; });
  Bytes pkt(1200, 0);
  p.enqueue(pkt.data(), pkt.size());
  CHECK_EQ(sent, 1);  // idle: the first packet does not wait for a timer
  for (int i = 0; i < 30; i++) p.enqueue(pkt.data(), pkt.size());
  CHECK(p.dropped() > 0);
  CHECK(p.queued_bytes() <= cfg.max_queue_bytes);
}

TEST(pc_send_parameters_come_from_the_answer_and_our_ssrc) {
  for (bool camera_offers : {false, true}) {
    EventLoop loop;
    pc::PeerConnection camera(loop, endpoint(true)), viewer(loop, endpoint(false));
    pc::PeerConnection& offerer = camera_offers ? camera : viewer;
    pc::PeerConnection& answerer = camera_offers ? viewer : camera;
    CHECK(!camera.send_parameters("video"));  // nothing negotiated yet
    auto offer = offerer.create_offer();
    CHECK(offer && offerer.set_local_description(*offer));
    if (!offer) continue;
    CHECK(!camera.send_parameters("video") || !camera_offers);  // an offer alone is not an agreement
    CHECK(answerer.set_remote_description({pc::SdpType::Offer, offer->sdp}));
    auto answer = answerer.create_answer();
    CHECK(answer && answerer.set_local_description(*answer));
    if (!answer) continue;
    CHECK(offerer.set_remote_description({pc::SdpType::Answer, answer->sdp}));

    auto p = camera.send_parameters("video");
    CHECK(p.has_value());
    if (!p) continue;
    CHECK_EQ(p->codec, std::string("H264"));
    CHECK(p->payload_type >= 96);
    CHECK(p->fmtp.find("packetization-mode=1") != std::string::npos);
    // The SSRC is the one the camera's own SDP announced.
    const std::string& camera_sdp = camera_offers ? offer->sdp : answer->sdp;
    char ssrc_line[40];
    std::snprintf(ssrc_line, sizeof ssrc_line, "a=ssrc:%u ", unsigned(p->ssrc));
    CHECK(camera_sdp.find(ssrc_line) != std::string::npos);
    CHECK(!viewer.send_parameters("video"));  // a recvonly viewer sends nothing
    CHECK(!camera.send_parameters("audio"));  // no audio m-line
  }
}

TEST(sdp_profile_level_id_comes_from_the_streams_sps) {
  // Step 36: the capability says 42e01f; a stream's SPS says what it really is.
  Bytes clip = file("h264_baseline_320x180.h264");
  h264::Stream s = h264::analyze(clip.data(), clip.size());
  CHECK(!s.params.sps.empty());
  if (s.params.sps.empty()) return;
  const h264::Sps& sps = s.params.sps.begin()->second;
  char want[8];
  std::snprintf(want, sizeof want, "%02x%02x%02x", unsigned(sps.profile_idc), unsigned(sps.constraint_flags), unsigned(sps.level_idc));
  CHECK_EQ(pc::h264_profile_level_id(clip.data(), clip.size()), std::string(want));
  CHECK_EQ(pc::h264_profile_level_id(clip.data(), 3), std::string(""));  // no SPS in three bytes

  sdp::MediaCapability video = pc::camera_video_capability();
  CHECK(video.codecs[0].fmtp.find("profile-level-id=42e01f") != std::string::npos);
  CHECK(pc::use_profile_level_of(video, clip.data(), clip.size()));
  CHECK(video.codecs[0].fmtp.find(std::string("profile-level-id=") + want) != std::string::npos);
  CHECK(video.codecs[0].fmtp.find("packetization-mode=1") != std::string::npos);  // the rest untouched
  // The P4 encoder's level 4.1 against a browser's level 3.1: the PROFILE matches, so they agree.
  sdp::Codec ours = video.codecs[0], browser = video.codecs[0];
  ours.fmtp = "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42c029";
  browser.fmtp = "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f";
  CHECK(sdp::codecs_match(browser, ours));
  browser.fmtp = "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640029";  // High: not ours
  CHECK(!sdp::codecs_match(browser, ours));
}

TEST(video_flows_from_a_streamer_to_a_viewer_through_ice_dtls_srtp) {
  // The x264 baseline clip (30 frames, IDR every 10) played 3x faster than
  // real time, sent paced, received and depacketized by a viewer.
  EventLoop loop;
  Bytes clip = file("h264_baseline_320x180.h264");
  media::FileSource source(loop, clip, 90, /*repeat=*/true);
  media::FrameBus bus(&source);

  std::vector<std::string> log;  // before the streamer: its destructor may still log
  pc::LocalStreamer streamer(loop, endpoint(true));
  rtp::Pacer::Config pacing;
  pacing.rate_bps = 5'000'000;
  streamer.set_video(&bus, pacing);
  streamer.on_log = [&](const std::string& s) { log.push_back(s); };

  pc::PeerConnection viewer(loop, endpoint(false));
  // The signaling path, in memory: the viewer offers (button 1 of call.html).
  streamer.on_message = [&](const pc::Message& m) {
    if (m.type == pc::MessageType::Answer) viewer.set_remote_description({pc::SdpType::Answer, m.sdp});
    if (m.type == pc::MessageType::Candidate) viewer.add_ice_candidate(m.candidate);
  };
  viewer.on_ice_candidate = [&](const pc::IceCandidate& c) {
    pc::Message m;
    m.type = pc::MessageType::Candidate;
    m.candidate = c;
    streamer.handle(m);
  };
  rtp::H264Depacketizer depack;
  std::vector<rtp::DepacketizedFrame> frames;
  uint32_t ssrc_seen = 0;
  uint8_t pt_seen = 0;
  viewer.on_rtp = [&](const uint8_t* p, size_t len) {
    rtp::Header h;
    size_t off, plen;
    if (rtp::parse_header(p, len, h, off, plen)) ssrc_seen = h.ssrc, pt_seen = h.payload_type;
    rtp::DepacketizedFrame f;
    if (depack.push(p, len, f)) frames.push_back(std::move(f));
  };

  auto offer = viewer.create_offer();
  CHECK(offer && viewer.set_local_description(*offer));
  if (!offer) return;
  pc::Message m;
  m.type = pc::MessageType::Offer;
  m.sdp = offer->sdp;
  streamer.handle(m);
  CHECK_EQ(bus.sink_count(), size_t(0));  // nothing flows before the connection is up
  CHECK(!source.running());

  run_until(loop, [&] { return frames.size() >= 45; }, 8000);
  CHECK(frames.size() >= 45);
  CHECK_EQ(bus.sink_count(), size_t(1));  // the viewer's sender
  CHECK(source.running());
  if (frames.size() < 45) return;

  // What the viewer got: the negotiated PT and announced SSRC, complete
  // frames starting with a keyframe, identical to the clip's frames.
  auto params = streamer.peer_connection()->send_parameters("video");
  CHECK(params.has_value());
  if (params) {
    CHECK_EQ(ssrc_seen, params->ssrc);
    CHECK_EQ(int(pt_seen), int(params->payload_type));
  }
  CHECK(frames[0].keyframe);
  h264::Stream s = h264::analyze(clip.data(), clip.size());
  std::vector<Bytes> clip_frames;
  for (const h264::AccessUnit& au : s.units)
    if (au.has_picture()) clip_frames.emplace_back(clip.begin() + long(au.offset), clip.begin() + long(au.offset + au.size));
  auto nals = [](const Bytes& b) {
    std::vector<Bytes> v;
    for (const h264::NalUnit& n : h264::split_annex_b(b.data(), b.size())) v.emplace_back(n.data, n.data + n.size);
    return v;
  };
  int wrong = 0;
  for (size_t i = 0; i < frames.size(); i++) {
    if (!frames[i].complete || frames[i].gap_before) wrong++;
    // The source loops over 30 frames; the first one sent was frame 0.
    if (nals(frames[i].annex_b) != nals(clip_frames[i % clip_frames.size()])) wrong++;
  }
  CHECK_EQ(wrong, 0);
  CHECK(streamer.pacer() && streamer.pacer()->dropped() == 0);

  // The viewer hangs up: the sender detaches, the source stops.
  pc::Message bye;
  bye.type = pc::MessageType::Bye;
  streamer.handle(bye);
  CHECK_EQ(bus.sink_count(), size_t(0));
  CHECK(!source.running());
  CHECK(streamer.video_sender() == nullptr);
  bool said_sending = false;
  for (const std::string& l : log) said_sending = said_sending || l.find("video: sending mid") != std::string::npos;
  CHECK(said_sending);
}
