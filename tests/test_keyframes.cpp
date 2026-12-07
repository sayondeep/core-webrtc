// Step 33 — keyframe requests: PLI and FIR in RTCP and SDP, the limiter's
// three rules, and recovery from loss through the whole stack.

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "core/loop.h"
#include "h264/pcm_encoder.h"
#include "media/file_source.h"
#include "media/frame_bus.h"
#include "pc/local_streamer.h"
#include "pc/peer_connection.h"
#include "platform/platform.h"
#include "rtp/h264_depacketizer.h"
#include "rtp/keyframe_requests.h"
#include "rtp/rtcp.h"
#include "rtp/rtcp_reporter.h"
#include "test.h"
#include "test_data.h"
#include "video/pattern.h"

using namespace wr;
using namespace wr::rtp;
using Outcome = KeyframeRequests::Outcome;

namespace {

// Runs a loop until `done` or the fail-safe. Both timers are cancelled before
// returning: one left armed would fire in the NEXT call, running a `check`
// that no longer exists (or stopping that wait early).
void run_until(EventLoop& loop, std::function<bool()> done, int64_t max_ms) {
  EventLoop::TimerId tick = 0;
  std::function<void()> check = [&] {
    if (done()) return loop.stop();
    tick = loop.add_timer(2, check);
  };
  tick = loop.add_timer(2, check);
  EventLoop::TimerId fail_safe = loop.add_timer(max_ms, [&] { loop.stop(); });
  loop.run();
  loop.cancel_timer(tick);
  loop.cancel_timer(fail_safe);
}
void wait_ms(EventLoop& loop, int64_t ms) { run_until(loop, [] { return false; }, ms); }

}  // namespace

// ---- RTCP: FIR on the wire, PLI and FIR into requests ----------------------------------------------

TEST(rtcp_fir_byte_for_byte) {
  Bytes b;
  rtcp::write_fir(b, 1, 0x12345678, 7);
  // FMT 4, PSFB, 4 words-1 | sender | media SSRC 0 | FCI: the stream asked, number 7, reserved
  CHECK_EQ(to_hex(b.data(), b.size()), std::string("84ce0004" "00000001" "00000000" "12345678" "07000000"));
  rtcp::Compound c;
  CHECK(rtcp::parse(b.data(), b.size(), c));
  CHECK(c.feedback.size() == 1 && c.feedback[0].fmt == rtcp::kFmtFir && c.feedback[0].media_ssrc == 0);
  CHECK(c.feedback.size() == 1 && c.feedback[0].fir.size() == 1 && c.feedback[0].fir[0].first == 0x12345678 &&
        c.feedback[0].fir[0].second == 7);
}

TEST(rtcp_reporter_turns_pli_and_new_firs_into_requests) {
  EventLoop loop;
  RtcpReporter::Config cfg;
  cfg.ssrc = 0xcafe;
  RtcpReporter r(loop, cfg, [](const uint8_t*, size_t) { return true; }, nullptr);
  std::vector<std::string> asked;
  r.on_keyframe_request = [&](const char* what) { asked.push_back(what); };
  auto feed = [&](const Bytes& b) { r.on_rtcp(b.data(), b.size()); };
  Bytes b;
  rtcp::write_rr(b, 1);
  rtcp::write_pli(b, 1, 0xcafe);
  feed(b);
  b.clear();
  rtcp::write_rr(b, 1);
  rtcp::write_pli(b, 1, 0xbeef);  // about another stream
  feed(b);
  for (uint8_t seq : {3, 3, 4}) {  // 3 again = the same request, resent
    b.clear();
    rtcp::write_rr(b, 1);
    rtcp::write_fir(b, 1, 0xcafe, seq);
    feed(b);
  }
  CHECK(asked == std::vector<std::string>({"PLI", "FIR", "FIR"}));
  CHECK_EQ(r.counters().pli, uint64_t(2));
  CHECK_EQ(r.counters().fir, uint64_t(3));
  CHECK_EQ(r.counters().fir_repeats, uint64_t(1));
  CHECK_EQ(r.counters().not_about_us, uint64_t(1));
}

// ---- SDP: we say we accept them, the answer keeps what both list -------------------------------------

TEST(sdp_answer_to_chrome_accepts_nack_pli_and_fir) {
  EventLoop loop;
  pc::Configuration c;
  c.media.push_back(pc::camera_video_capability());
  c.ice.loopback_only = true;
  pc::PeerConnection camera(loop, c);
  std::string error;
  CHECK(camera.set_remote_description({pc::SdpType::Offer, test_data("chrome_offer.sdp")}, &error));
  auto answer = camera.create_answer(&error);
  CHECK(answer.has_value());
  if (!answer) return;
  // Chrome offered goog-remb, transport-cc, ccm fir, nack, nack pli for H.264:
  // only the three we act on come back (nack since Step 34).
  std::vector<std::string> fb;
  for (size_t at = 0; (at = answer->sdp.find("a=rtcp-fb:", at)) != std::string::npos; at++) {
    size_t sp = answer->sdp.find(' ', at), eol = answer->sdp.find("\r\n", at);
    fb.push_back(answer->sdp.substr(sp + 1, eol - sp - 1));
  }
  CHECK(fb == std::vector<std::string>({"nack", "nack pli", "ccm fir"}));

  // A viewer that does not list them gets none (it would not send them anyway).
  pc::Configuration v = c;
  v.media[0].can_send = false;
  v.media[0].can_recv = true;
  v.media[0].rids.clear();
  v.media[0].codecs[0].rtcp_fb.clear();
  pc::PeerConnection viewer(loop, v), camera2(loop, c);
  auto offer = viewer.create_offer();
  CHECK(offer && viewer.set_local_description(*offer));
  if (!offer) return;
  CHECK(camera2.set_remote_description({pc::SdpType::Offer, offer->sdp}));
  auto answer2 = camera2.create_answer();
  CHECK(answer2 && answer2->sdp.find("a=rtcp-fb:") == std::string::npos);
}

// ---- the limiter's three rules ----------------------------------------------------------------------

TEST(keyframe_requests_forward_absorb_and_stale) {
  EventLoop loop;
  int asked = 0;
  KeyframeRequests k(loop, {}, [&] { asked++; });
  CHECK(k.request(-1) == Outcome::Forwarded);
  CHECK_EQ(asked, 1);
  // Rule 1: a burst of PLIs before the keyframe comes: one keyframe.
  for (int i = 0; i < 5; i++) CHECK(k.request(20) == Outcome::AlreadyComing);
  CHECK_EQ(asked, 1);
  // The keyframe is handed over; its last packet leaves in 50 ms.
  k.keyframe_sent(50);
  // Rule 2: RTT 40 ms: requests in the next 50 + 40 ms were sent before the
  // viewer had it.
  CHECK(k.request(40) == Outcome::Stale);
  wait_ms(loop, 60);
  CHECK(k.request(40) == Outcome::Stale);
  wait_ms(loop, 60);  // now ~120 ms after: a new loss, a new request
  // Rule 3: but the last forward was only ~120 ms ago: deferred to 300 ms.
  CHECK(k.request(40) == Outcome::Deferred);
  CHECK(k.request(40) == Outcome::AlreadyComing);  // it is waiting already
  CHECK_EQ(asked, 1);
  run_until(loop, [&] { return asked == 2; }, 1000);
  CHECK_EQ(asked, 2);
  const KeyframeRequests::Counters& c = k.counters();
  CHECK_EQ(c.requests, uint64_t(10));
  CHECK_EQ(c.forwarded, uint64_t(2));
  CHECK_EQ(c.already_coming, uint64_t(6));
  CHECK_EQ(c.stale, uint64_t(2));
  CHECK_EQ(c.deferred, uint64_t(1));
}

TEST(keyframe_requests_a_deferred_one_is_answered_by_any_keyframe) {
  EventLoop loop;
  int asked = 0;
  KeyframeRequests k(loop, {}, [&] { asked++; });
  CHECK(k.request(-1) == Outcome::Forwarded);
  wait_ms(loop, 30);
  k.keyframe_sent(0);
  CHECK(k.counters().last_response_ms >= 30 && k.counters().last_response_ms < 200);  // the source's reaction time
  wait_ms(loop, 20);
  CHECK(k.request(-1) == Outcome::Deferred);
  wait_ms(loop, 20);
  k.keyframe_sent(0);  // the GOP's own keyframe, or another viewer's
  wait_ms(loop, 400);
  CHECK_EQ(asked, 1);  // the deferred request was answered without asking again
}

TEST(keyframe_requests_give_up_on_a_source_that_never_answers) {
  EventLoop loop;
  int asked = 0;
  KeyframeRequests::Config cfg;
  cfg.give_up_ms = 100;
  KeyframeRequests k(loop, cfg, [&] { asked++; });
  CHECK(k.request(-1) == Outcome::Forwarded);
  CHECK(k.request(-1) == Outcome::AlreadyComing);
  wait_ms(loop, 320);  // past give_up_ms and min_interval_ms
  CHECK(k.request(-1) == Outcome::Forwarded);
  CHECK_EQ(asked, 2);
  CHECK_EQ(k.counters().gave_up, uint64_t(1));
}

// ---- recovery through the whole stack ----------------------------------------------------------------

TEST(lost_packets_bring_a_pli_and_a_keyframe_and_the_video_recovers) {
  // A stream with ONE keyframe, at the start (our encoder, Step 28, with an
  // endless GOP): without keyframe requests a single loss would break the
  // picture for good. One packet in 150 is lost on purpose, at random.
  h264::EncoderConfig ec;
  ec.width = 160;
  ec.height = 96;
  ec.keyframe_interval = 100000;
  h264::PcmEncoder enc(ec);
  CHECK(enc.ok());
  Bytes clip;
  for (int n = 0; n < 60; n++) {
    video::Frame f = video::test_pattern(ec.width, ec.height, n);
    h264::Picture pic{f.width, f.height, f.y.data(), f.u.data(), f.v.data(), f.width, f.cw()};
    Bytes au = enc.encode(pic);
    clip.insert(clip.end(), au.begin(), au.end());
  }
  EventLoop loop;
  media::FileSource source(loop, clip, 60, /*repeat=*/true);
  CHECK(source.ok());
  media::FrameBus bus(&source);

  pc::Configuration cam;
  cam.media.push_back(pc::camera_video_capability());
  cam.ice.loopback_only = true;
  pc::Configuration view = cam;
  view.media[0].can_send = false;
  view.media[0].can_recv = true;
  view.media[0].rids.clear();

  pc::LocalStreamer streamer(loop, cam);
  rtp::Pacer::Config pacing;
  // 3 Mbit/s: bursts of 3 packets per 5 ms. On the P4 this one loop does
  // BOTH ends' SRTP (~1 ms per packet in all); at 8 Mbit/s the pacer fell
  // behind, sped up (its 2 s rule) and overflowed lwIP's 6-datagram socket
  // queue: no keyframe ever arrived whole.
  pacing.rate_bps = 3'000'000;
  streamer.set_video(&bus, pacing);
  streamer.set_rtcp_interval_ms(100);
  streamer.set_loss_simulation(150);
  pc::PeerConnection viewer(loop, view);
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

  // The viewer behaves like Chrome's: a frame with a hole breaks the picture
  // until a whole keyframe; while broken, a PLI at most every 100 ms.
  rtp::H264Depacketizer depack;
  bool broken = false;
  int64_t broken_since = 0, last_pli = -1000;
  std::vector<int64_t> recoveries;  // ms from the break to a whole keyframe
  int frames = 0, keyframes = 0, plis = 0, shown = 0;
  auto send_pli = [&](int64_t now) {
    auto p = streamer.peer_connection() ? streamer.peer_connection()->send_parameters("video") : std::nullopt;
    if (!p || now - last_pli < 100) return;
    last_pli = now;
    Bytes b;
    rtcp::write_rr(b, 1);
    rtcp::write_pli(b, 1, p->ssrc);
    if (viewer.send_rtcp(b.data(), b.size())) plis++;
  };
  viewer.on_rtp = [&](const uint8_t* p, size_t n) {
    rtp::DepacketizedFrame f;
    if (!depack.push(p, n, f)) return;
    frames++;
    int64_t now = EventLoop::now_ms();
    if (f.keyframe) keyframes++;
    bool whole = f.complete && !f.gap_before;
    if (broken && f.keyframe && whole) {
      broken = false;
      recoveries.push_back(now - broken_since);
    } else if (!whole && !broken) {
      broken = true;
      broken_since = now;
    }
    if (broken) send_pli(now);
    else shown++;
  };

  auto offer = viewer.create_offer();
  CHECK(offer && viewer.set_local_description(*offer));
  if (!offer) return;
  pc::Message m;
  m.type = pc::MessageType::Offer;
  m.sdp = offer->sdp;
  streamer.handle(m);

  run_until(loop, [&] { return recoveries.size() >= 4 && !broken; }, 10000);
  {
    const KeyframeRequests* kr = streamer.keyframe_requests();
    std::string r;
    for (int64_t ms : recoveries) r += " " + std::to_string(ms);
    std::printf("      recovery: %d frames (%d shown, %d keyframes), %llu lost on purpose, %d PLI sent, "
                "requests %llu -> %llu passed on (%llu stale, %llu already coming, %llu deferred), recoveries (ms):%s%s; pacer: burst %zu, longest wait %lld ms, %llu refused\n",
                frames, shown, keyframes, (unsigned long long)streamer.dropped_on_purpose(), plis,
                kr ? (unsigned long long)kr->counters().requests : 0ULL, kr ? (unsigned long long)kr->counters().forwarded : 0ULL,
                kr ? (unsigned long long)kr->counters().stale : 0ULL, kr ? (unsigned long long)kr->counters().already_coming : 0ULL,
                kr ? (unsigned long long)kr->counters().deferred : 0ULL, r.c_str(), broken ? " (still broken)" : "",
                streamer.pacer() ? streamer.pacer()->max_burst() : size_t(0),
                streamer.pacer() ? (long long)streamer.pacer()->max_wait_ms() : 0LL,
                streamer.pacer() ? (unsigned long long)streamer.pacer()->send_failures() : 0ULL);
  }
  CHECK(recoveries.size() >= 4);
  CHECK(!broken);
  const KeyframeRequests* k = streamer.keyframe_requests();
  CHECK(k != nullptr);
  if (!k) return;
  // Every break ended with a keyframe that was ASKED for (the clip has only
  // one), well within a second on loopback (the 300 ms rule included).
  for (int64_t ms : recoveries) CHECK(ms < 800);
  CHECK(keyframes >= 1 + int(recoveries.size()));
  CHECK(k->counters().forwarded >= recoveries.size());
  CHECK(plis >= int(recoveries.size()));
  CHECK(streamer.rtcp()->counters().pli >= uint64_t(recoveries.size()));
  // Not one keyframe per PLI: the limiter absorbs repeats.
  CHECK(k->counters().forwarded <= k->counters().requests);
  CHECK(streamer.dropped_on_purpose() > 0);
  CHECK(shown > frames / 2);  // most of the time there was a picture
}

TEST(a_late_joiner_gets_a_keyframe_at_once) {
  // The plan's check for Step 33. The stream already runs for someone else
  // (a recorder: a plain sink) when the viewer connects, in the middle of a
  // 10 s GOP. Without asking, the viewer would see nothing for up to 10 s.
  h264::EncoderConfig ec;
  ec.width = 160;
  ec.height = 96;
  ec.keyframe_interval = 100000;
  h264::PcmEncoder enc(ec);
  Bytes clip;
  for (int n = 0; n < 300; n++) {
    video::Frame f = video::test_pattern(ec.width, ec.height, n);
    h264::Picture pic{f.width, f.height, f.y.data(), f.u.data(), f.v.data(), f.width, f.cw()};
    Bytes au = enc.encode(pic);
    clip.insert(clip.end(), au.begin(), au.end());
  }
  EventLoop loop;
  media::FileSource source(loop, clip, 30, /*repeat=*/true);
  media::FrameBus bus(&source);
  struct Recorder : media::FrameSink {
    int frames = 0, keyframes = 0;
    void on_frame(const media::FramePtr& f) override { frames++, keyframes += f->keyframe; }
  } recorder;
  bus.attach(&recorder);  // starts the source: its first frame is the keyframe
  wait_ms(loop, 600);     // ~18 frames in: no keyframe for the next ~9 s
  CHECK_EQ(recorder.keyframes, 1);

  pc::Configuration cam;
  cam.media.push_back(pc::camera_video_capability());
  cam.ice.loopback_only = true;
  pc::Configuration view = cam;
  view.media[0].can_send = false;
  view.media[0].can_recv = true;
  view.media[0].rids.clear();
  std::vector<std::string> log;  // before the streamer: its destructor still logs
  pc::LocalStreamer streamer(loop, cam);
  rtp::Pacer::Config pacing;
  pacing.rate_bps = 3'000'000;  // as above: the P4's 6-datagram socket queue
  streamer.set_video(&bus, pacing);
  streamer.on_log = [&](const std::string& s) { log.push_back(s); };
  int64_t connected_ms = -1, picture_ms = -1;
  streamer.on_connection_state = [&](pc::SessionId, pc::ConnectionState s) {
    if (s == pc::ConnectionState::Connected) connected_ms = EventLoop::now_ms();
  };
  pc::PeerConnection viewer(loop, view);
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
  viewer.on_rtp = [&](const uint8_t* p, size_t n) {
    rtp::DepacketizedFrame f;
    if (depack.push(p, n, f) && f.keyframe && f.complete && picture_ms < 0) picture_ms = EventLoop::now_ms();
  };
  auto offer = viewer.create_offer();
  CHECK(offer && viewer.set_local_description(*offer));
  if (!offer) return;
  pc::Message m;
  m.type = pc::MessageType::Offer;
  m.sdp = offer->sdp;
  streamer.handle(m);
  run_until(loop, [&] { return picture_ms >= 0; }, 5000);
  CHECK(connected_ms >= 0 && picture_ms >= 0);
  std::printf("      late joiner: first whole keyframe %lld ms after \"connected\"\n", (long long)(picture_ms - connected_ms));
  CHECK(picture_ms - connected_ms < 500);  // one frame tick (33 ms) + pacing, not ~9 s
  CHECK_EQ(recorder.keyframes, 2);         // the recorder got the same extra keyframe
  bool asked = false;
  for (const std::string& l : log) asked = asked || l.find("join -> keyframe requested") != std::string::npos;
  CHECK(asked);
  bus.detach(&recorder);
}
