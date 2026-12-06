// Step 32 — RTCP: the packets byte by byte, a receiver's statistics, a
// sender's reports, and both ends together through ICE + DTLS + SRTCP.

#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "core/loop.h"
#include "media/file_source.h"
#include "media/frame_bus.h"
#include "pc/local_streamer.h"
#include "pc/peer_connection.h"
#include "platform/platform.h"
#include "rtp/receive_stats.h"
#include "rtp/rtcp.h"
#include "rtp/rtcp_reporter.h"
#include "rtp/rtp.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::rtp;

namespace {

std::string hx(const Bytes& b) { return to_hex(b.data(), b.size()); }
Bytes unhex(const std::string& s) {
  Bytes b;
  for (size_t i = 0; i + 1 < s.size(); i += 2) b.push_back(uint8_t(std::stoi(s.substr(i, 2), nullptr, 16)));
  return b;
}
bool parses(const Bytes& b, rtcp::Compound& c, std::string* why = nullptr) { return rtcp::parse(b.data(), b.size(), c, why); }

// An RTP packet with just a header and `payload` bytes.
Bytes rtp_packet(uint16_t seq, uint32_t ts, uint32_t ssrc, size_t payload = 100) {
  Header h;
  h.payload_type = 96;
  h.sequence = seq;
  h.timestamp = ts;
  h.ssrc = ssrc;
  Bytes p(kHeaderLen + payload, 0xab);
  write_header(h, p.data());
  return p;
}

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

}  // namespace

// ---- NTP time and RTT ---------------------------------------------------------------------------

TEST(rtcp_ntp_time_conversions) {
  // 1 January 1970 is 2 208 988 800 s after 1 January 1900 = 0x83aa7e80.
  CHECK_EQ(rtcp::ntp_from_unix_us(0), uint64_t(0x83aa7e80ULL << 32));
  // 1.5 s later: half a second is 0x80000000 in the 32-bit fraction.
  uint64_t t = rtcp::ntp_from_unix_us(1'500'000);
  CHECK_EQ(t, uint64_t(0x83aa7e8180000000ULL));
  // The compact form (LSR, DLSR): the middle 32 bits, 16.16 seconds.
  CHECK_EQ(rtcp::ntp_compact(t), uint32_t(0x7e818000));
  CHECK_EQ(rtcp::compact_to_us(0x00010000), int64_t(1'000'000));
  CHECK_EQ(rtcp::us_to_compact(500'000), uint32_t(0x8000));
  CHECK_EQ(rtcp::us_to_compact(1), uint32_t(0));  // resolution 1/65536 s = 15.3 µs
  // There and back, to the microsecond, for a date in 2026.
  int64_t now = 1'796'000'000'123'457LL;
  CHECK_EQ(rtcp::unix_us_from_ntp(rtcp::ntp_from_unix_us(now)), now);
  // Our steady NTP clock moves exactly with the steady clock.
  uint64_t a = rtcp::ntp_from_steady_us(1'000'000), b = rtcp::ntp_from_steady_us(3'500'000);
  CHECK_EQ(rtcp::unix_us_from_ntp(b) - rtcp::unix_us_from_ntp(a), int64_t(2'500'000));
}

TEST(rtcp_rtt_from_lsr_and_dlsr) {
  // Our SR left at 3 s (LSR), the viewer held it 1.5 s (DLSR), its RR came back at 5 s.
  CHECK_EQ(rtcp::rtt_us(0x00050000, 0x00030000, 0x00018000), int64_t(500'000));
  // Across the wrap of the 32-bit compact clock (every 18.2 hours).
  CHECK_EQ(rtcp::rtt_us(0x00008000, 0xffff0000, 0x00008000), int64_t(1'000'000));
  CHECK_EQ(rtcp::rtt_us(0x00050000, 0, 0), int64_t(-1));  // LSR 0: no SR of ours yet
  CHECK_EQ(rtcp::rtt_us(0x00050000, 0x00050000, 2), int64_t(0));  // rounding, a tick below zero
  CHECK_EQ(rtcp::rtt_us(0x00050000, 0x00060000, 0), int64_t(-1));  // from the future: nonsense
}

// ---- writers: known answers ------------------------------------------------------------------------

TEST(rtcp_writes_sr_sdes_bye_byte_for_byte) {
  Bytes b;
  rtcp::SenderInfo si;
  si.ntp = 0xe5f1a2b380000000ULL;
  si.rtp_timestamp = 90000;  // 0x00015f90
  si.packets = 100;          // 0x64
  si.octets = 120000;        // 0x0001d4c0
  rtcp::write_sr(b, 0x12345678, si);
  //            V=2,RC=0 SR  len 6 words-1   SSRC     NTP seconds   fraction    RTP       packets   octets
  CHECK_EQ(hx(b), std::string("80c80006" "12345678" "e5f1a2b3" "80000000" "00015f90" "00000064" "0001d4c0"));

  b.clear();
  rtcp::write_sdes_cname(b, 0x12345678, "abcd");
  // SC=1, SDES, 3 words-1 | SSRC | CNAME=1, length 4, "abcd" | END + 1 zero to the boundary
  CHECK_EQ(hx(b), std::string("81ca0003" "12345678" "0104" "61626364" "0000"));

  b.clear();
  rtcp::write_bye(b, 0x12345678);
  CHECK_EQ(hx(b), std::string("81cb0001" "12345678"));

  b.clear();
  rtcp::write_pli(b, 1, 0x12345678);
  CHECK_EQ(hx(b), std::string("81ce0002" "00000001" "12345678"));  // FMT 1, PSFB

  b.clear();
  rtcp::write_nack(b, 1, 0x12345678, {100, 101, 105, 117, 118});
  // (100, bits 0 and 4 = 101, 105) and (117, bit 0 = 118): 117 is 17 after 100, past the mask.
  CHECK_EQ(hx(b), std::string("81cd0004" "00000001" "12345678" "00640011" "00750001"));
}

TEST(rtcp_report_block_round_trip_and_signed_loss) {
  rtcp::ReportBlock blk;
  blk.ssrc = 0x12345678;
  blk.fraction_lost = 0x40;     // 64/256 = 25 %
  blk.cumulative_lost = -3;     // duplicates outnumber losses
  blk.highest_seq = 0x00010005;  // one wrap, then seq 5
  blk.jitter = 0x123;
  blk.lsr = 0xa2b38000;
  blk.dlsr = 0x00010000;  // held one second
  Bytes b;
  rtcp::write_rr(b, 1, {blk});
  CHECK_EQ(hx(b), std::string("81c90007" "00000001" "12345678" "40fffffd" "00010005" "00000123" "a2b38000" "00010000"));
  rtcp::Compound c;
  CHECK(parses(b, c));
  CHECK_EQ(c.reports.size(), size_t(1));
  if (c.reports.empty() || c.reports[0].blocks.empty()) return;
  const rtcp::ReportBlock& r = c.reports[0].blocks[0];
  CHECK(!c.reports[0].has_sender_info);
  CHECK_EQ(r.ssrc, blk.ssrc);
  CHECK_EQ(int(r.fraction_lost), 0x40);
  CHECK_EQ(r.cumulative_lost, int32_t(-3));
  CHECK_EQ(r.highest_seq, blk.highest_seq);
  CHECK_EQ(r.jitter, blk.jitter);
  CHECK_EQ(r.lsr, blk.lsr);
  CHECK_EQ(r.dlsr, blk.dlsr);
  // Too much loss for 24 bits: clamped, not wrapped into a negative number.
  blk.cumulative_lost = 20'000'000;
  b.clear();
  rtcp::write_rr(b, 1, {blk});
  CHECK(parses(b, c) && c.reports[0].blocks[0].cumulative_lost == 0x7fffff);
}

TEST(rtcp_sdes_padding_for_every_cname_length) {
  // The chunk always ends with at least one zero byte, on a 32-bit boundary.
  for (size_t n = 0; n < 12; n++) {
    std::string name(n, 'x');
    Bytes b;
    rtcp::write_sdes_cname(b, 7, name);
    CHECK_EQ(b.size() % 4, size_t(0));
    CHECK(b.back() == 0);
    rtcp::Compound c;
    CHECK(parses(b, c));
    CHECK(c.cnames.size() == 1 && c.cnames[0].first == 7 && c.cnames[0].second == name);
  }
}

// ---- parser ------------------------------------------------------------------------------------

TEST(rtcp_parses_chromes_empty_receiver_report_from_step21) {
  // Step 21's SRTCP packets, decrypted (test_srtp.cpp): Chrome receiving
  // nothing yet reports from SSRC 1 with no blocks.
  rtcp::Compound c;
  CHECK(parses(unhex("80c9000100000001"), c));
  CHECK_EQ(c.packets, 1);
  CHECK(c.reports.size() == 1 && c.reports[0].ssrc == 1 && c.reports[0].blocks.empty());
}

TEST(rtcp_parses_a_compound_packet_in_order) {
  Bytes b;
  rtcp::SenderInfo si;
  si.packets = 5;
  rtcp::write_sr(b, 0xaa, si);
  rtcp::write_sdes_cname(b, 0xaa, "cam");
  rtcp::write_pli(b, 0xaa, 0xbb);
  rtcp::write_nack(b, 0xaa, 0xbb, {65535, 0, 3});  // across the wrap
  // An XR (type 207) we do not read: stepped over by its length.
  for (uint8_t x : {0x80, 0xcf, 0x00, 0x01, 0x00, 0x00, 0x00, 0xaa}) b.push_back(x);
  rtcp::write_bye(b, 0xaa);
  rtcp::Compound c;
  std::string why;
  CHECK(parses(b, c, &why));
  CHECK_EQ(c.packets, 6);
  CHECK(c.reports.size() == 1 && c.reports[0].has_sender_info && c.reports[0].sender.packets == 5);
  CHECK(c.cnames.size() == 1 && c.cnames[0].second == "cam");
  CHECK_EQ(c.feedback.size(), size_t(2));
  if (c.feedback.size() == 2) {
    CHECK(c.feedback[0].type == rtcp::kPSFB && c.feedback[0].fmt == rtcp::kFmtPli && c.feedback[0].media_ssrc == 0xbb);
    CHECK(c.feedback[1].nack == std::vector<uint16_t>({65535, 0, 3}));
  }
  CHECK_EQ(c.other, 1);
  CHECK(c.byes.size() == 1 && c.byes[0] == 0xaa);
  CHECK_EQ(rtcp::describe(b.data(), b.size()),
           std::string("SR from 0x000000aa (0 reports) + SDES from 0x000000aa + PLI from 0x000000aa + "
                       "NACK from 0x000000aa + XR from 0x000000aa + BYE from 0x000000aa"));
}

TEST(rtcp_rejects_malformed_packets) {
  Bytes good;
  rtcp::SenderInfo si;
  rtcp::write_sr(good, 1, si);
  rtcp::write_sdes_cname(good, 1, "abc");
  rtcp::Compound c;
  std::string why;
  CHECK(!parses(Bytes{}, c, &why));
  CHECK(!parses(unhex("80c900"), c, &why));                     // 3 bytes
  CHECK(!parses(unhex("40c9000100000001"), c, &why));           // version 1
  CHECK(!parses(unhex("80c9000200000001"), c, &why));           // says 12 bytes, has 8
  CHECK(why.find("runs past") != std::string::npos);
  CHECK(!parses(unhex("81c9000100000001"), c, &why));           // RC=1, no room for the block
  CHECK(!parses(unhex("81ca0002000000010105616263"), c, &why));  // SDES item longer than the packet
  CHECK(!parses(unhex("81ca000100000001"), c, &why));           // SDES chunk with no END
  CHECK(!parses(unhex("81cd000100000001"), c, &why));           // NACK without its media SSRC
  // Padding is allowed on the LAST packet only.
  Bytes pad = unhex("a0c90002000000010000000" "4");  // P=1, RR + 4 bytes of padding (the last says 4)
  CHECK(parses(pad, c, &why));
  Bytes pad_first = pad;
  pad_first.insert(pad_first.end(), good.begin(), good.end());
  CHECK(!parses(pad_first, c, &why));
  // Every truncation of a good compound packet: refused cleanly, never read past the end
  // (ASan checks the "never").
  for (size_t n = 1; n < good.size(); n++) {
    Bytes cut(good.begin(), good.begin() + long(n));
    // Cut exactly after the SR (28 bytes), what is left is a valid RTCP datagram.
    CHECK(parses(cut, c) == (n == 28));
  }
  CHECK(parses(good, c));
}

// ---- the receiver's side (RFC 3550 A.1, A.3, A.8) ---------------------------------------------------

TEST(receive_stats_loss_across_the_sequence_wrap) {
  ReceiveStatistics st;
  rtcp::ReportBlock b;
  CHECK(!st.report_block(0, b));  // nothing received: nothing to report
  // 65530 ... 65535, 0 ... 5, with 2 lost: 12 expected, 11 received.
  uint16_t seq = 65530;
  for (int i = 0; i < 12; i++, seq++) {
    if (seq == 2) continue;
    Bytes p = rtp_packet(seq, 1000, 0x55);
    st.on_rtp(p.data(), p.size(), 0);
  }
  CHECK_EQ(st.extended_highest(), uint32_t(65536 + 5));  // one wrap
  CHECK_EQ(st.expected(), int64_t(12));
  CHECK_EQ(st.lost(), int64_t(1));
  CHECK(st.report_block(0, b));
  CHECK_EQ(b.ssrc, uint32_t(0x55));
  CHECK_EQ(int(b.fraction_lost), 256 / 12);  // 21: one in twelve
  CHECK_EQ(b.cumulative_lost, int32_t(1));
  CHECK_EQ(b.highest_seq, uint32_t(0x00010005));
  // The next interval loses nothing: fraction back to 0, the total stays.
  for (int i = 0; i < 4; i++, seq++) {
    Bytes p = rtp_packet(seq, 1000, 0x55);
    st.on_rtp(p.data(), p.size(), 0);
  }
  CHECK(st.report_block(0, b));
  CHECK_EQ(int(b.fraction_lost), 0);
  CHECK_EQ(b.cumulative_lost, int32_t(1));
  // A late copy of 2 arrives, then two duplicates: received exceeds expected.
  for (int i = 0; i < 3; i++) {
    Bytes p = rtp_packet(2, 1000, 0x55);
    st.on_rtp(p.data(), p.size(), 0);
  }
  CHECK(st.report_block(0, b));
  CHECK_EQ(b.cumulative_lost, int32_t(-2));  // why the field is signed
  CHECK_EQ(b.highest_seq, uint32_t(0x00010009));  // a late packet does not move it
  // Another source's packets are not counted.
  Bytes other = rtp_packet(500, 1, 0x66);
  st.on_rtp(other.data(), other.size(), 0);
  CHECK_EQ(st.extended_highest(), uint32_t(0x00010009));
}

TEST(receive_stats_fraction_lost_counts_only_the_last_interval) {
  ReceiveStatistics st;
  rtcp::ReportBlock b;
  Bytes p = rtp_packet(10, 0, 1);
  st.on_rtp(p.data(), p.size(), 0);
  CHECK(st.report_block(0, b));
  p = rtp_packet(20, 0, 1);  // 11..19 lost, 20 arrives: 9 of the 10 expected since the last report
  st.on_rtp(p.data(), p.size(), 0);
  CHECK(st.report_block(0, b));
  CHECK_EQ(int(b.fraction_lost), 9 * 256 / 10);  // 230
  CHECK_EQ(b.cumulative_lost, int32_t(9));
}

TEST(receive_stats_jitter_is_zero_on_an_even_network_and_grows_on_delay) {
  ReceiveStatistics st;  // 90 kHz
  // 25 frames/s: 3600 ticks = 40 ms apart, arriving exactly 40 ms apart (any constant delay).
  int64_t delay = 7'000;
  uint16_t seq = 0;
  for (int f = 0; f < 20; f++) {
    // Three packets per frame, sent 1 ms apart by a pacer: not jitter.
    for (int k = 0; k < 3; k++) {
      Bytes p = rtp_packet(seq++, uint32_t(f * 3600), 9);
      st.on_rtp(p.data(), p.size(), f * 40'000 + delay + k * 1000);
    }
  }
  CHECK_EQ(st.jitter(), uint32_t(0));
  // One frame 10 ms late: |D| = 900 ticks, J = 900/16 = 56.
  Bytes p = rtp_packet(seq++, 20 * 3600, 9);
  st.on_rtp(p.data(), p.size(), 20 * 40'000 + delay + 10'000);
  CHECK_EQ(st.jitter(), uint32_t(56));
  CHECK(st.jitter_ms() > 0.6 && st.jitter_ms() < 0.65);
}

TEST(receive_stats_echoes_the_last_sender_report) {
  ReceiveStatistics st;
  Bytes p = rtp_packet(1, 0, 0x77);
  st.on_rtp(p.data(), p.size(), 0);
  rtcp::ReportBlock b;
  CHECK(st.report_block(1'000'000, b));
  CHECK(b.lsr == 0 && b.dlsr == 0);  // no SR yet
  uint64_t ntp = 0xe5f1a2b3c0000000ULL;
  st.on_sender_report(0x77, ntp, 2'000'000);
  CHECK(st.report_block(2'250'000, b));
  CHECK_EQ(b.lsr, uint32_t(0xa2b3c000));      // the middle 32 bits
  CHECK_EQ(b.dlsr, uint32_t(65536 / 4));      // held 250 ms
  st.on_sender_report(0x99, ntp + 1, 2'100'000);  // another source's SR: ignored
  CHECK(st.report_block(2'250'000, b) && b.lsr == 0xa2b3c000);
}

// ---- the sender's side ---------------------------------------------------------------------------

TEST(rtcp_reporter_sends_rr_then_sr_reads_reports_and_says_bye) {
  EventLoop loop;
  std::vector<Bytes> out;
  RtcpReporter::Config cfg;
  cfg.ssrc = 0xc0ffee;
  cfg.cname = "camera-cname";
  cfg.interval_ms = 40;
  RtcpReporter r(
      loop, cfg, [&](const uint8_t* p, size_t n) { return out.emplace_back(p, p + n), true; },
      [](int64_t steady_us) { return uint32_t(steady_us * 9 / 100); });  // a 90 kHz clock
  r.start();
  run_until(loop, [&] { return !out.empty(); }, 1000);
  CHECK_EQ(out.size(), size_t(1));
  rtcp::Compound c;
  // Nothing sent yet: not a sender, an empty RR (+ SDES).
  CHECK(!out.empty() && parses(out[0], c) && c.reports.size() == 1 && !c.reports[0].has_sender_info);
  CHECK(c.cnames.size() == 1 && c.cnames[0].first == 0xc0ffee && c.cnames[0].second == "camera-cname");

  // Three packets of 100 + 200 + 300 payload bytes leave.
  for (size_t n : {100, 200, 300}) {
    Bytes p = rtp_packet(1, 0, 0xc0ffee, n);
    r.on_rtp_sent(p.data(), p.size());
  }
  run_until(loop, [&] { return out.size() >= 3; }, 1000);
  CHECK(out.size() >= 3);
  if (out.size() < 3) return;
  rtcp::Compound sr1, sr2;
  CHECK(parses(out[1], sr1) && parses(out[2], sr2));
  CHECK(sr1.reports.size() == 1 && sr1.reports[0].has_sender_info);
  if (sr1.reports.empty() || sr2.reports.empty()) return;
  const rtcp::SenderInfo& a = sr1.reports[0].sender;
  const rtcp::SenderInfo& b = sr2.reports[0].sender;
  CHECK_EQ(a.packets, uint32_t(3));
  CHECK_EQ(a.octets, uint32_t(600));  // payload only: the 12-byte headers do not count
  // The two clocks of an SR describe the same instant: between two SRs, the
  // NTP time and the RTP time advance by the same amount (±1 tick of rounding).
  int64_t ntp_us = rtcp::unix_us_from_ntp(b.ntp) - rtcp::unix_us_from_ntp(a.ntp);
  int64_t rtp_ticks = int64_t(b.rtp_timestamp - a.rtp_timestamp);
  CHECK(ntp_us > 0);
  CHECK(rtp_ticks - ntp_us * 9 / 100 >= -1 && rtp_ticks - ntp_us * 9 / 100 <= 1);
  // Randomised intervals of 40 ms × 0.5 ... 1.5.
  CHECK(ntp_us >= 18'000 && ntp_us < 120'000);

  // The viewer echoes our last SR at once (DLSR 0): an RTT of about 0.
  rtcp::ReportBlock blk;
  blk.ssrc = 0xc0ffee;
  blk.fraction_lost = 128;
  blk.cumulative_lost = 4;
  blk.highest_seq = 1234;
  blk.jitter = 180;
  blk.lsr = rtcp::ntp_compact(b.ntp);
  rtcp::ReportBlock about_other = blk;
  about_other.ssrc = 0xbad;  // a block about someone else's stream
  about_other.cumulative_lost = 999;
  Bytes rr;
  rtcp::write_rr(rr, 1, {about_other, blk});
  rtcp::write_pli(rr, 1, 0xc0ffee);
  rtcp::write_nack(rr, 1, 0xc0ffee, {7, 8, 9});
  r.on_rtcp(rr.data(), rr.size());
  const RtcpReporter::Remote& rem = r.remote();
  CHECK(rem.valid);
  CHECK_EQ(rem.reporter_ssrc, uint32_t(1));
  CHECK_EQ(rem.cumulative_lost, int32_t(4));  // from OUR block, not the other one
  CHECK(rem.fraction_lost == 0.5);
  CHECK_EQ(rem.highest_seq, uint32_t(1234));
  CHECK(rem.jitter_ms == 2.0);  // 180 ticks / 90 kHz
  CHECK(rem.rtt_us >= 0 && rem.rtt_us < 200'000);  // the time since that SR left
  CHECK_EQ(r.counters().report_blocks, uint64_t(1));
  CHECK_EQ(r.counters().pli, uint64_t(1));
  CHECK_EQ(r.counters().nacked_packets, uint64_t(3));
  Bytes junk = unhex("80c9000500000001");
  r.on_rtcp(junk.data(), junk.size());
  CHECK_EQ(r.counters().malformed, uint64_t(1));

  // Last words: SR + SDES + BYE, then silence.
  size_t before = out.size();
  CHECK(r.send_bye());
  CHECK_EQ(out.size(), before + 1);
  CHECK(parses(out.back(), c) && c.byes.size() == 1 && c.byes[0] == 0xc0ffee && c.reports[0].has_sender_info);
  CHECK(!r.send_bye());  // once
  run_until(loop, [] { return false; }, 150);
  CHECK_EQ(out.size(), before + 1);
}

// ---- both ends: camera and viewer through ICE, DTLS, SRTP / SRTCP -------------------------------------

TEST(rtcp_between_a_streamer_and_a_viewer_gives_rtt_and_loss) {
  EventLoop loop;
  std::string clip_s = test_data("h264_baseline_320x180.h264");
  Bytes clip(clip_s.begin(), clip_s.end());
  media::FileSource source(loop, clip, 90, /*repeat=*/true);
  media::FrameBus bus(&source);

  pc::Configuration cam_cfg;
  cam_cfg.media.push_back(pc::camera_video_capability());
  cam_cfg.ice.loopback_only = true;
  pc::Configuration view_cfg = cam_cfg;
  view_cfg.media[0].can_send = false;
  view_cfg.media[0].can_recv = true;
  view_cfg.media[0].rids.clear();

  std::vector<std::string> log;  // before the streamer: its destructor may still log
  pc::LocalStreamer streamer(loop, cam_cfg);
  rtp::Pacer::Config pacing;
  pacing.rate_bps = 5'000'000;
  streamer.set_video(&bus, pacing);
  streamer.set_rtcp_interval_ms(100);
  streamer.on_log = [&](const std::string& s) { log.push_back(s); };

  pc::PeerConnection viewer(loop, view_cfg);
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

  // The viewer does what Chrome does: counts what arrives, notes our SRs,
  // and every 100 ms sends an RR from SSRC 1.
  ReceiveStatistics stats;
  std::vector<rtcp::Report> srs;
  std::vector<uint64_t> received_at_sr;  // packets the viewer had when each SR arrived
  std::string cname_seen;
  bool bye_seen = false;
  viewer.on_rtp = [&](const uint8_t* p, size_t n) { stats.on_rtp(p, n, platform::now_us()); };
  viewer.on_rtcp = [&](const uint8_t* p, size_t n) {
    rtcp::Compound c;
    if (!rtcp::parse(p, n, c)) return;
    for (const rtcp::Report& r : c.reports)
      if (r.has_sender_info) {
        stats.on_sender_report(r.ssrc, r.sender.ntp, platform::now_us());
        srs.push_back(r);
        received_at_sr.push_back(stats.received());
      }
    for (auto& cn : c.cnames) cname_seen = cn.second;
    if (!c.byes.empty()) bye_seen = true;
  };
  std::function<void()> send_rr = [&] {
    rtcp::ReportBlock b;
    if (stats.report_block(platform::now_us(), b)) {
      Bytes rr;
      rtcp::write_rr(rr, 1, {b});
      viewer.send_rtcp(rr.data(), rr.size());
    }
    loop.add_timer(100, send_rr);
  };
  loop.add_timer(100, send_rr);

  auto offer = viewer.create_offer();
  CHECK(offer && viewer.set_local_description(*offer));
  if (!offer) return;
  pc::Message m;
  m.type = pc::MessageType::Offer;
  m.sdp = offer->sdp;
  streamer.handle(m);

  auto rtt_known = [&] {
    const RtcpReporter* r = streamer.rtcp();
    return r && r->remote().rtt_us >= 0 && r->counters().report_blocks >= 3 && srs.size() >= 3;
  };
  run_until(loop, rtt_known, 8000);
  CHECK(rtt_known());
  if (!rtt_known()) return;

  const RtcpReporter& rep = *streamer.rtcp();
  // Loopback, one process: the round trip is the event loop's own latency.
  CHECK(rep.remote().rtt_us < 100'000);
  CHECK_EQ(rep.remote().reporter_ssrc, uint32_t(1));
  CHECK_EQ(rep.remote().cumulative_lost, int32_t(0));
  CHECK(rep.remote().fraction_lost == 0.0);
  CHECK(rep.remote().highest_seq != 0);
  CHECK_EQ(rep.counters().malformed, uint64_t(0));

  // Our SRs as the viewer saw them: our SSRC and CNAME (from our SDP), and a
  // packet count equal to what had ARRIVED — RTP and RTCP share one path, in
  // order, so every packet counted in an SR got there before it.
  auto params = streamer.peer_connection()->send_parameters("video");
  CHECK(params.has_value());
  if (params) {
    CHECK_EQ(srs[0].ssrc, params->ssrc);
    CHECK_EQ(cname_seen, params->cname);
    CHECK(!params->cname.empty());
  }
  for (size_t i = 0; i < srs.size(); i++) CHECK_EQ(uint64_t(srs[i].sender.packets), received_at_sr[i]);
  // The SR's RTP time is on the same clock as the packets: NTP and RTP advance together.
  const rtcp::SenderInfo &a = srs.front().sender, &b = srs.back().sender;
  int64_t ntp_us = rtcp::unix_us_from_ntp(b.ntp) - rtcp::unix_us_from_ntp(a.ntp);
  int64_t ticks = int64_t(b.rtp_timestamp - a.rtp_timestamp);
  CHECK(ntp_us > 0 && std::abs(ticks - ntp_us * 9 / 100) <= 1);

  // Hang up: the camera's last RTCP says BYE, and the viewer gets it.
  pc::Message bye;
  bye.type = pc::MessageType::Bye;
  streamer.handle(bye);
  run_until(loop, [&] { return bye_seen; }, 1000);
  CHECK(bye_seen);
  bool logged_rtt = false, logged_bye = false;
  for (const std::string& l : log) {
    logged_rtt = logged_rtt || l.find("-> RTT") != std::string::npos;
    logged_bye = logged_bye || l.find("BYE sent") != std::string::npos;
  }
  CHECK(logged_rtt && logged_bye);
}
