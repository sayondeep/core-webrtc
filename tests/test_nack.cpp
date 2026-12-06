// Step 34 — NACK: the sender's packet history and its rules, the receiver's
// NACK tracker, resends ahead of media in the pacer, and lost packets
// repaired through the whole stack without a keyframe.

#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "core/loop.h"
#include "h264/pcm_encoder.h"
#include "media/file_source.h"
#include "media/frame_bus.h"
#include "pc/local_streamer.h"
#include "pc/peer_connection.h"
#include "rtp/h264_depacketizer.h"
#include "rtp/nack_tracker.h"
#include "rtp/pacer.h"
#include "rtp/packet_history.h"
#include "rtp/rtcp.h"
#include "rtp/rtp.h"
#include "test.h"
#include "video/pattern.h"

using namespace wr;
using namespace wr::rtp;
using Verdict = PacketHistory::Verdict;

namespace {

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

Bytes packet_of(uint16_t seq, size_t size = 100) {
  Bytes b(size, uint8_t(seq));
  b[0] = uint8_t(seq >> 8);
  return b;
}

}  // namespace

// ---- the sender's history ----------------------------------------------------------------------

TEST(packet_history_finds_packets_across_the_wrap) {
  PacketHistory h({});
  for (uint16_t s = 65530, i = 0; i < 12; i++, s++) {
    Bytes p = packet_of(s);
    h.store(s, p.data(), p.size(), 0);
  }
  CHECK_EQ(h.packets(), size_t(12));
  for (uint16_t s : {uint16_t(65530), uint16_t(65535), uint16_t(0), uint16_t(5)}) {
    const Bytes* p = nullptr;
    CHECK(h.request(s, -1, 0, &p) == Verdict::Resend);
    CHECK(p && *p == packet_of(s));  // the very bytes that were sent
  }
  const Bytes* p = nullptr;
  CHECK(h.request(65529, -1, 0, &p) == Verdict::NotFound);  // before the first
  CHECK(h.request(6, -1, 0, &p) == Verdict::NotFound);      // not sent yet
  CHECK_EQ(h.counters().resent, uint64_t(4));
  CHECK_EQ(h.counters().not_found, uint64_t(2));
}

TEST(packet_history_forgets_by_age_and_by_bytes) {
  PacketHistory::Config cfg;
  cfg.max_age_ms = 1000;
  cfg.max_bytes = 10 * 100;
  PacketHistory h(cfg);
  for (uint16_t s = 0; s < 5; s++) {
    Bytes p = packet_of(s);
    h.store(s, p.data(), p.size(), 0);
  }
  const Bytes* p = nullptr;
  CHECK(h.request(0, -1, 1000, &p) == Verdict::Resend);   // 1000 ms old: still kept
  CHECK(h.request(1, -1, 1001, &p) == Verdict::NotFound);  // older than max_age_ms
  CHECK_EQ(h.packets(), size_t(0));
  for (uint16_t s = 5; s < 25; s++) {
    Bytes q = packet_of(s);
    h.store(s, q.data(), q.size(), 2000);
  }
  CHECK_EQ(h.packets(), size_t(10));  // the byte limit: the newest 10
  CHECK(h.request(14, -1, 2000, &p) == Verdict::NotFound);
  CHECK(h.request(15, -1, 2000, &p) == Verdict::Resend);
  CHECK_EQ(h.counters().peak_bytes, size_t(1000));
  // A jump in the numbers (a new sender) starts the history afresh.
  Bytes q = packet_of(500);
  h.store(500, q.data(), q.size(), 2000);
  CHECK_EQ(h.packets(), size_t(1));
}

TEST(packet_history_keeps_its_packets_across_a_small_gap) {
  // Step 36, found on the P4: one packet could not be encrypted (no memory),
  // so it was never stored; the next store must not throw the history away.
  PacketHistory h({});
  for (uint16_t s : {uint16_t(65534), uint16_t(65535), uint16_t(0), /* 1 and 2 never stored */ uint16_t(3), uint16_t(4)}) {
    Bytes p = packet_of(s);
    h.store(s, p.data(), p.size(), 0);
  }
  const Bytes* p = nullptr;
  for (uint16_t s : {uint16_t(65534), uint16_t(0), uint16_t(3), uint16_t(4)}) {
    CHECK(h.request(s, -1, 0, &p) == Verdict::Resend);
    CHECK(p && *p == packet_of(s));
  }
  CHECK(h.request(1, -1, 0, &p) == Verdict::NotFound);  // the gap itself: nothing to resend
  CHECK(h.request(2, -1, 0, &p) == Verdict::NotFound);
  CHECK_EQ(h.bytes(), size_t(500));  // the gap holds no bytes
  // A step backwards is a new sequence.
  Bytes q = packet_of(2);
  h.store(2, q.data(), q.size(), 0);
  CHECK_EQ(h.packets(), size_t(1));
}

TEST(packet_history_resends_once_per_rtt_and_within_its_budget) {
  PacketHistory::Config cfg;
  cfg.max_resend_bps = 80'000;  // 10 bytes per ms; at most 100 ms = 1000 bytes saved up
  PacketHistory h(cfg);
  for (uint16_t s = 0; s < 30; s++) {
    Bytes p = packet_of(s);
    h.store(s, p.data(), p.size(), 0);
  }
  const Bytes* p = nullptr;
  CHECK(h.request(3, 50, 0, &p) == Verdict::Resend);
  CHECK(h.request(3, 50, 49, &p) == Verdict::TooSoon);  // asked again before our resend could arrive
  CHECK(h.request(3, 50, 50, &p) == Verdict::Resend);   // one RTT later: lost again, resend
  // The budget: 1000 bytes at once, then 10 bytes per ms.
  int resent = 0, limited = 0;
  for (uint16_t s = 10; s < 30; s++) (h.request(s, 50, 50, &p) == Verdict::Resend ? resent : limited)++;
  CHECK(resent >= 7 && resent <= 9);  // ~800 bytes left after the two resends of 3
  CHECK(limited > 0);
  CHECK(h.request(29, 50, 70, &p) == Verdict::Resend);  // 20 ms later: 200 bytes more
  CHECK_EQ(h.counters().too_soon, uint64_t(1));
}

// ---- the receiver's tracker --------------------------------------------------------------------

TEST(nack_tracker_asks_for_gaps_once_per_rtt) {
  NackTracker t;
  t.on_packet(100, 0);
  t.on_packet(101, 0);
  t.on_packet(105, 10);  // 102, 103, 104 missing
  CHECK_EQ(t.missing(), size_t(3));
  CHECK(t.due(10, 30) == std::vector<uint16_t>({102, 103, 104}));
  CHECK(t.due(20, 30).empty());  // asked 10 ms ago, RTT 30 ms: too soon
  t.on_packet(103, 25);          // a resend arrives
  CHECK_EQ(t.recovered(), uint64_t(1));
  CHECK(t.due(40, 30) == std::vector<uint16_t>({102, 104}));
  t.on_packet(103, 41);  // a duplicate: nothing changes
  CHECK_EQ(t.recovered(), uint64_t(1));
}

TEST(nack_tracker_gives_up_and_keeps_the_order_across_the_wrap) {
  NackTracker::Config cfg;
  cfg.max_tries = 3;
  cfg.max_age_ms = 1000;
  NackTracker t(cfg);
  t.on_packet(65533, 0);
  t.on_packet(2, 0);  // 65534, 65535, 0, 1 missing
  CHECK(t.due(0, 10) == std::vector<uint16_t>({65534, 65535, 0, 1}));  // in sending order
  CHECK_EQ(t.due(10, 10).size(), size_t(4));
  CHECK_EQ(t.due(20, 10).size(), size_t(4));
  CHECK(t.due(30, 10).empty());  // three tries each: given up (a keyframe must do now)
  CHECK_EQ(t.gave_up(), uint64_t(4));
  t.on_packet(10, 40);
  CHECK(t.due(1100, 10).empty());  // too old before it was ever answered
  NackTracker big;
  big.on_packet(0, 0);
  big.on_packet(20000, 0);  // not loss we could repair
  CHECK_EQ(big.missing(), size_t(0));
}

// ---- the pacer's priority lane ------------------------------------------------------------------

TEST(pacer_sends_resends_ahead_of_waiting_media) {
  EventLoop loop;
  std::vector<int> order;
  std::vector<bool> kinds;
  rtp::Pacer::Config cfg;
  cfg.rate_bps = 1'000'000;  // 625 bytes per 5 ms: one 1000-byte packet per interval or so
  rtp::Pacer p(loop, cfg, [&](const uint8_t* d, size_t, bool resend) {
    order.push_back(d[0]);
    kinds.push_back(resend);
    return true;
  });
  Bytes pkt(1000, 0);
  for (int i = 0; i < 6; i++) pkt[0] = uint8_t(i), p.enqueue(pkt.data(), pkt.size());
  pkt[0] = 100, p.enqueue(pkt.data(), pkt.size(), true);
  pkt[0] = 101, p.enqueue(pkt.data(), pkt.size(), true);
  run_until(loop, [&] { return order.size() == 8; }, 2000);
  // 0 left at once (idle pacer); then the two resends, in their order; then the media.
  CHECK(order == std::vector<int>({0, 100, 101, 1, 2, 3, 4, 5}));
  CHECK(kinds.size() == 8 && kinds[1] && kinds[2] && !kinds[3]);
}

// ---- through the whole stack -----------------------------------------------------------------------

TEST(lost_packets_are_resent_and_every_frame_arrives_whole) {
  // ONE keyframe at the start and keyframe requests switched OFF: whatever
  // is repaired here is repaired by resending alone. One packet in 40 lost.
  h264::EncoderConfig ec;
  ec.width = 160;
  ec.height = 96;
  ec.keyframe_interval = 100000;
  h264::PcmEncoder enc(ec);
  Bytes clip;
  std::vector<Bytes> clip_frames;
  for (int n = 0; n < 120; n++) {
    video::Frame f = video::test_pattern(ec.width, ec.height, n);
    h264::Picture pic{f.width, f.height, f.y.data(), f.u.data(), f.v.data(), f.width, f.cw()};
    Bytes au = enc.encode(pic);
    clip.insert(clip.end(), au.begin(), au.end());
  }
  EventLoop loop;
  media::FileSource source(loop, clip, 60, /*repeat=*/false);
  media::FrameBus bus(&source);

  pc::Configuration cam;
  cam.media.push_back(pc::camera_video_capability());
  cam.ice.loopback_only = true;
  pc::Configuration view = cam;
  view.media[0].can_send = false;
  view.media[0].can_recv = true;
  view.media[0].rids.clear();
  std::vector<std::string> log;  // before the streamer: its destructor may still log
  pc::LocalStreamer streamer(loop, cam);
  rtp::Pacer::Config pacing;
  pacing.rate_bps = 3'000'000;  // the P4's 6-datagram socket queue (Step 33)
  streamer.set_video(&bus, pacing);
  streamer.set_rtcp_interval_ms(100);
  streamer.set_loss_simulation(40);
  streamer.set_keyframe_requests(false);
  streamer.on_log = [&](const std::string& s) { log.push_back(s); };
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

  // The viewer keeps every packet by sequence number (a jitter buffer's job,
  // B2, done here at the end) and NACKs every gap, every 10 ms.
  NackTracker tracker;
  std::map<uint16_t, Bytes> got;
  std::map<uint16_t, int64_t> missing_since;
  int64_t slowest_repair = 0;
  uint16_t highest = 0;
  bool any = false;
  uint32_t media_ssrc = 0;
  viewer.on_rtp = [&](const uint8_t* p, size_t n) {
    Header h;
    size_t off, plen;
    if (!parse_header(p, n, h, off, plen)) return;
    int64_t now = EventLoop::now_ms();
    media_ssrc = h.ssrc;
    if (any && seq_newer(h.sequence, highest)) {
      for (uint16_t s = uint16_t(highest + 1); s != h.sequence; s++) missing_since[s] = now;
    }
    if (!any || seq_newer(h.sequence, highest)) highest = h.sequence;
    any = true;
    auto m = missing_since.find(h.sequence);
    if (m != missing_since.end()) {
      if (now - m->second > slowest_repair) slowest_repair = now - m->second;
      missing_since.erase(m);
    }
    tracker.on_packet(h.sequence, now);
    got[h.sequence] = Bytes(p, p + n);
  };
  int nacks_sent = 0;
  std::function<void()> ask = [&] {
    std::vector<uint16_t> due = tracker.due(EventLoop::now_ms(), 5);
    if (!due.empty() && media_ssrc) {
      Bytes b;
      rtcp::write_rr(b, 1);
      rtcp::write_nack(b, 1, media_ssrc, due);
      if (viewer.send_rtcp(b.data(), b.size())) nacks_sent++;
    }
    loop.add_timer(10, ask);
  };
  loop.add_timer(10, ask);

  auto offer = viewer.create_offer();
  CHECK(offer && viewer.set_local_description(*offer));
  if (!offer) return;
  pc::Message m;
  m.type = pc::MessageType::Offer;
  m.sdp = offer->sdp;
  streamer.handle(m);

  // The whole clip (120 frames at 60 fps = 2 s), then until nothing is missing.
  run_until(loop, [&] { return !source.running() && any && tracker.missing() == 0 && streamer.pacer() &&
                                streamer.pacer()->queued_packets() == 0; }, 10000);
  const PacketHistory* hist = streamer.packet_history();
  CHECK(hist != nullptr);
  if (!hist || got.empty()) return;
  std::printf("      nack: %llu lost on purpose, %d NACKs sent, %llu packets asked for -> %llu resent; "
              "slowest repair %lld ms; history peak %zu packets, %zu kB\n",
              (unsigned long long)streamer.dropped_on_purpose(), nacks_sent, (unsigned long long)hist->counters().requested,
              (unsigned long long)hist->counters().resent, (long long)slowest_repair, hist->counters().peak_packets,
              hist->counters().peak_bytes / 1024);

  // No hole from the first packet to the last.
  uint16_t first = got.begin()->first;
  size_t holes = 0;
  for (uint16_t s = first; s != uint16_t(highest + 1); s++) holes += got.count(s) == 0;
  CHECK_EQ(holes, size_t(0));
  CHECK(streamer.dropped_on_purpose() >= 10);
  CHECK(tracker.recovered() > 0);
  CHECK_EQ(tracker.gave_up(), uint64_t(0));
  CHECK(hist->counters().resent >= tracker.recovered());
  CHECK(slowest_repair < 300);  // a round trip or a few on loopback, not a GOP
  // In order, every frame comes back whole and as encoded: no keyframe was needed.
  H264Depacketizer depack;
  int frames = 0, broken = 0;
  for (uint16_t s = first; s != uint16_t(highest + 1); s++) {
    DepacketizedFrame f;
    const Bytes& p = got[s];
    if (depack.push(p.data(), p.size(), f)) frames++, broken += !f.complete || f.gap_before;
  }
  CHECK_EQ(frames, 120);
  CHECK_EQ(broken, 0);
  CHECK_EQ(streamer.keyframe_requests()->counters().forwarded, uint64_t(0));
}
