// Step 30b — RTP (RFC 3550 §5.1) and H.264 over RTP (RFC 6184): header,
// packetiser shapes and limits, round trips through the depacketiser, loss,
// sequence wrap, SRTP while copying, .pcap files.
//
// Independent checks: the packet counts must equal Step 29's
// count_rtp_packets() (written from the RFC separately, a step earlier);
// every frame must come back byte for byte; encrypted packets must decrypt
// with Step 22's Receiver to the plain packets.

#include <algorithm>
#include <string>
#include <vector>

#include "h264/access_unit.h"
#include "h264/pcm_encoder.h"
#include "h264/stats.h"
#include "media/frame.h"
#include "platform/platform.h"
#include "rtp/h264_depacketizer.h"
#include "rtp/h264_packetizer.h"
#include "rtp/pcap.h"
#include "rtp/rtp.h"
#include "rtp/video_sender.h"
#include "srtp/srtp.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::rtp;

namespace {

Bytes file(const char* name) {
  std::string s = test_data(name);
  return Bytes(s.begin(), s.end());
}

// The frames of an Annex B file, capture times 1/30 s apart.
std::vector<media::FramePtr> frames_of(const Bytes& stream) {
  std::vector<media::FramePtr> out;
  h264::Stream s = h264::analyze(stream.data(), stream.size());
  uint32_t n = 0;
  for (const h264::AccessUnit& au : s.units) {
    if (!au.has_picture()) continue;
    Bytes b(stream.begin() + long(au.offset), stream.begin() + long(au.offset + au.size));
    out.push_back(media::make_h264_frame(std::move(b), 1000000 + int64_t(n) * 1000000 / 30, n));
    n++;
  }
  return out;
}

// A frame made of NAL units of the given sizes (each: header byte of `type`, then filler).
media::FramePtr frame_with(const std::vector<std::pair<uint8_t, size_t>>& units) {
  Bytes b;
  uint8_t fill = 1;
  for (auto [type, size] : units) {
    b.insert(b.end(), {0, 0, 0, 1});
    b.push_back(uint8_t(0x60 | type));  // NRI 3
    for (size_t i = 1; i < size; i++) b.push_back(uint8_t(0x80 | (fill++ & 0x7f)));  // never 00: no false start codes
  }
  return media::make_h264_frame(std::move(b), 0, 0);
}

// The NAL units a frame sends (what the depacketiser must give back).
std::vector<Bytes> sent_nals(const media::Frame& f) {
  std::vector<Bytes> v;
  for (const media::NalRange& n : f.nals)
    if (n.size && n.type != 9) v.emplace_back(f.data.begin() + n.offset, f.data.begin() + n.offset + n.size);
  return v;
}
std::vector<Bytes> nals_of(const Bytes& annex_b) {
  std::vector<Bytes> v;
  for (const h264::NalUnit& n : h264::split_annex_b(annex_b.data(), annex_b.size()))
    v.emplace_back(n.data, n.data + n.size);
  return v;
}

struct Packet {
  Bytes bytes;
  bool last;
};
std::vector<Packet> send_all(VideoSender::Config cfg, const std::vector<media::FramePtr>& frames) {
  std::vector<Packet> out;
  VideoSender s(cfg, [&](const uint8_t* p, size_t len, const media::Frame&, bool last) {
    out.push_back({Bytes(p, p + len), last});
  });
  for (const auto& f : frames) s.on_frame(f);
  return out;
}

const uint8_t kKey[16] = {0xe1, 0xf9, 0x7a, 0x0d, 0x3e, 0x01, 0x8b, 0xe0, 0xd6, 0x4f, 0xa3, 0x2c, 0x06, 0xde, 0x41, 0x39};
const uint8_t kSalt[14] = {0x0e, 0xc6, 0x75, 0xad, 0x49, 0x8a, 0xfe, 0xeb, 0xb6, 0x96, 0x0b, 0x3a, 0xab, 0xe6};

}  // namespace

TEST(rtp_header_round_trip_and_the_optional_parts) {
  Header h;
  h.marker = true;
  h.payload_type = 96;
  h.sequence = 0xfffe;
  h.timestamp = 0x89abcdef;
  h.ssrc = 0x01020304;
  uint8_t b[kHeaderLen];
  write_header(h, b);
  CHECK_EQ(int(b[0]), 0x80);           // V=2
  CHECK_EQ(int(b[1]), 0x80 | 96);      // M + PT
  Header r;
  size_t off, len;
  CHECK(parse_header(b, sizeof b, r, off, len));
  CHECK(r.marker && r.payload_type == 96 && r.sequence == 0xfffe && r.timestamp == 0x89abcdef && r.ssrc == 0x01020304);
  CHECK_EQ(off, size_t(12));
  CHECK_EQ(len, size_t(0));

  // 2 CSRCs, a 1-word header extension, 4 payload bytes, 3 bytes of padding.
  Bytes p(b, b + 12);
  p[0] = 0x80 | 0x20 | 0x10 | 2;
  p.insert(p.end(), 8, 0xcc);                  // CSRCs
  p.insert(p.end(), {0xbe, 0xde, 0x00, 0x01});  // extension header: 1 word follows
  p.insert(p.end(), 4, 0xee);                  // the extension word
  p.insert(p.end(), {1, 2, 3, 4});             // payload
  p.insert(p.end(), {0, 0, 3});                // padding, last byte = count
  CHECK(parse_header(p.data(), p.size(), r, off, len));
  CHECK_EQ(off, size_t(12 + 8 + 8));
  CHECK_EQ(len, size_t(4));
  // Broken: version 1, cut-off CSRCs, padding longer than the payload.
  Bytes v1 = p;
  v1[0] = 0x40;
  CHECK(!parse_header(v1.data(), v1.size(), r, off, len));
  CHECK(!parse_header(p.data(), 15, r, off, len));
  Bytes pad = p;
  pad.back() = 200;
  CHECK(!parse_header(pad.data(), pad.size(), r, off, len));
  // Serial-number comparison across the wrap.
  CHECK(seq_newer(1, 65535));
  CHECK(!seq_newer(65535, 1));
  CHECK(seq_newer(100, 50));
}

TEST(rtp_h264_keyframe_shapes_byte_by_byte) {
  // SPS 20 + PPS 5 + IDR 5000: one STAP-A, then 5 FU-As (4999 bytes / 1176).
  media::FramePtr f = frame_with({{7, 20}, {8, 5}, {5, 5000}});
  H264Packetizer pk;
  pk.begin(*f);
  RtpPayload p;
  std::vector<Bytes> payloads;
  std::vector<PayloadKind> kinds;
  std::vector<bool> last;
  while (pk.next(p)) {
    Bytes joined;
    for (const Piece& x : p.pieces) joined.insert(joined.end(), x.data, x.data + x.size);
    CHECK_EQ(joined.size(), p.size);
    CHECK(p.size <= h264::kDefaultRtpPayload);
    payloads.push_back(joined);
    kinds.push_back(p.kind);
    last.push_back(p.last);
  }
  CHECK_EQ(payloads.size(), size_t(6));
  if (payloads.size() != 6) return;
  // STAP-A: 0x78 = F 0, NRI 3, type 24; then 00 14 SPS(20), 00 05 PPS(5).
  CHECK(kinds[0] == PayloadKind::StapA);
  CHECK_EQ(int(payloads[0][0]), 0x78);
  CHECK_EQ(int(payloads[0][1]), 0x00);
  CHECK_EQ(int(payloads[0][2]), 20);
  CHECK_EQ(int(payloads[0][3]), 0x67);  // the SPS's own header
  CHECK_EQ(int(payloads[0][23]), 0);    // PPS size: 00 05
  CHECK_EQ(int(payloads[0][24]), 5);
  CHECK_EQ(payloads[0].size(), size_t(1 + 2 + 20 + 2 + 5));
  // FU-As: indicator 0x7c (NRI 3, type 28); header S=1 then 0 0 0 then E=1, type 5.
  for (int i = 1; i <= 5; i++) {
    CHECK(kinds[size_t(i)] == PayloadKind::FuA);
    CHECK_EQ(int(payloads[size_t(i)][0]), 0x7c);
  }
  CHECK_EQ(int(payloads[1][1]), 0x80 | 5);
  CHECK_EQ(int(payloads[2][1]), 5);
  CHECK_EQ(int(payloads[5][1]), 0x40 | 5);
  CHECK_EQ(payloads[1].size(), size_t(1178));        // full: 2 + 1176
  CHECK_EQ(payloads[5].size(), size_t(2 + 4999 - 4 * 1176));
  // The piece data continues the NAL payload exactly: FU 1 starts at its byte 1.
  CHECK(payloads[1][2] == f->data[f->nals[2].offset + 1]);
  // The marker only on the last.
  CHECK(!last[0] && !last[4] && last[5]);
}

TEST(rtp_h264_size_limits_exactly) {
  auto count = [](size_t size, size_t max = 1178) {
    media::FramePtr f = frame_with({{1, size}});
    H264Packetizer pk(max);
    pk.begin(*f);
    RtpPayload p;
    std::vector<PayloadKind> k;
    while (pk.next(p)) k.push_back(p.kind);
    return k;
  };
  CHECK(count(1178) == std::vector<PayloadKind>{PayloadKind::Single});  // exactly the limit: whole
  CHECK(count(1179) == std::vector<PayloadKind>({PayloadKind::FuA, PayloadKind::FuA}));
  CHECK(count(1176) == std::vector<PayloadKind>{PayloadKind::Single});  // alone: STAP-A overhead would not fit
  CHECK_EQ(count(1 + 1176 * 3).size(), size_t(3));
  CHECK_EQ(count(2 + 1176 * 3).size(), size_t(4));
  CHECK_EQ(count(10, 3).size(), size_t(9));  // the smallest limit: 1 data byte per FU-A
  // A STAP-A filled to the byte: 1 + 3 x (2 + 390) = 1177, then a 4th unit goes alone.
  media::FramePtr f = frame_with({{1, 390}, {1, 390}, {1, 390}, {1, 390}});
  H264Packetizer pk;
  pk.begin(*f);
  RtpPayload p;
  CHECK(pk.next(p) && p.kind == PayloadKind::StapA && p.nal_count == 3 && p.size == 1177 && !p.last);
  CHECK(pk.next(p) && p.kind == PayloadKind::Single && p.last);
  CHECK(!pk.next(p));
  // Access-unit delimiters are not sent; an AUD-only frame sends nothing.
  media::FramePtr aud = frame_with({{9, 2}, {1, 100}});
  pk.begin(*aud);
  CHECK(pk.next(p) && p.kind == PayloadKind::Single && p.nal_type == 1 && p.last);
}

TEST(rtp_h264_agrees_with_step_29s_count) {
  // Two implementations, a step apart: every frame of every test stream, and
  // frames of random unit sizes, at three payload limits.
  std::vector<media::FramePtr> all;
  for (const char* name : {"h264_baseline_320x180.h264", "h264_main_bframes.h264", "h264_high_1080p.h264",
                           "h264_high422_10bit_1080p.h264"})
    for (auto& f : frames_of(file(name))) all.push_back(f);
  uint32_t seed = 12345;
  auto rnd = [&] { return seed = seed * 1103515245 + 12345, (seed >> 8) & 0xffff; };
  for (int i = 0; i < 300; i++) {
    std::vector<std::pair<uint8_t, size_t>> units;
    int n = 1 + int(rnd() % 6);
    for (int u = 0; u < n; u++) units.push_back({uint8_t(1 + rnd() % 8), size_t(1 + rnd() % 4000)});
    all.push_back(frame_with(units));
  }
  int mismatches = 0;
  for (size_t max : {size_t(1178), size_t(500), size_t(3)})
    for (auto& f : all) {
      std::vector<size_t> sizes;
      for (const media::NalRange& n : f->nals)
        if (n.type != 9) sizes.push_back(n.size);
      h264::Packets want = h264::count_rtp_packets(sizes, max);
      H264Packetizer pk(max);
      pk.begin(*f);
      RtpPayload p;
      int single = 0, stap = 0, fu = 0;
      while (pk.next(p)) {
        if (p.size > max) mismatches++;
        (p.kind == PayloadKind::Single ? single : p.kind == PayloadKind::StapA ? stap : fu)++;
      }
      if (single != want.single || stap != want.stap_a || fu != want.fu_a) mismatches++;
    }
  CHECK_EQ(mismatches, 0);
}

TEST(rtp_every_frame_comes_back_byte_for_byte) {
  for (const char* name : {"h264_baseline_320x180.h264", "h264_main_bframes.h264", "h264_high_1080p.h264"}) {
    std::vector<media::FramePtr> frames = frames_of(file(name));
    VideoSender::Config cfg;
    cfg.max_payload = 300;  // small packets: lots of FU-As and STAP-As even at 320x180
    std::vector<Packet> packets = send_all(cfg, frames);
    H264Depacketizer d;
    std::vector<DepacketizedFrame> got;
    for (const Packet& p : packets) {
      DepacketizedFrame f;
      if (d.push(p.bytes.data(), p.bytes.size(), f)) got.push_back(std::move(f));
    }
    CHECK_EQ(got.size(), frames.size());
    if (got.size() != frames.size()) continue;
    int wrong = 0, markers = 0;
    for (const Packet& p : packets) markers += p.last;
    for (size_t i = 0; i < frames.size(); i++) {
      if (nals_of(got[i].annex_b) != sent_nals(*frames[i])) wrong++;
      if (!got[i].complete || got[i].gap_before || got[i].keyframe != frames[i]->keyframe) wrong++;
      // 1/30 s apart on the 90 kHz clock: 3000 ticks, ±1 because the capture
      // times are whole microseconds (33 333 µs -> 2999.97 ticks).
      uint32_t step = i > 0 ? got[i].timestamp - got[i - 1].timestamp : 3000;
      if (step < 2999 || step > 3001) wrong++;
    }
    CHECK_EQ(wrong, 0);
    CHECK_EQ(markers, int(frames.size()));  // exactly one marker per frame
    CHECK_EQ(d.bad_packets(), uint64_t(0));
  }
}

TEST(rtp_sequence_numbers_wrap_and_timestamps_follow_capture_time) {
  std::vector<media::FramePtr> frames = frames_of(file("h264_baseline_320x180.h264"));
  VideoSender::Config cfg;
  cfg.max_payload = 200;
  cfg.first_sequence = 65530;
  cfg.first_timestamp = 0xffffff00;  // the timestamp wraps too, after one frame
  cfg.ssrc = 0x11223344;
  std::vector<Packet> packets = send_all(cfg, frames);
  CHECK(packets.size() > 20);
  Header h;
  size_t off, len;
  uint16_t expect = 65530;
  bool seq_ok = true;
  for (const Packet& p : packets) {
    CHECK(parse_header(p.bytes.data(), p.bytes.size(), h, off, len));
    seq_ok = seq_ok && h.sequence == expect && h.ssrc == 0x11223344 && h.payload_type == 96;
    expect++;
  }
  CHECK(seq_ok);  // 65530 ... 65535, 0, 1 ...
  H264Depacketizer d;
  int complete = 0;
  for (const Packet& p : packets) {
    DepacketizedFrame f;
    if (d.push(p.bytes.data(), p.bytes.size(), f) && f.complete && !f.gap_before) complete++;
  }
  CHECK_EQ(complete, int(frames.size()));  // the wrap is not a gap
  // Timestamps from capture time: a frame captured 25 ms late is 2250 ticks late.
  VideoSender s(cfg, [](const uint8_t*, size_t, const media::Frame&, bool) {});
  s.on_frame(frames[0]);
  CHECK_EQ(s.timestamp_for(frames[0]->capture_us), uint32_t(0xffffff00));
  CHECK_EQ(s.timestamp_for(frames[0]->capture_us + 25000), uint32_t(0xffffff00u + 2250));  // wrapped
}

TEST(rtp_loss_drops_broken_units_never_hands_on_half_a_unit) {
  // One frame: SPS + PPS (STAP-A), a 3000-byte IDR (3 FU-As), a small slice.
  media::FramePtr f = frame_with({{7, 20}, {8, 5}, {5, 3000}, {1, 50}});
  VideoSender::Config cfg;
  cfg.first_sequence = 100;
  std::vector<Packet> packets = send_all(cfg, {f, f});  // twice: the second frame's packets serve as "the next frame"
  // Packets per frame: STAP-A, FU, FU, FU, single = 5.
  CHECK_EQ(packets.size(), size_t(10));
  if (packets.size() != 10) return;
  auto run = [&](std::vector<int> drop, DepacketizedFrame& out) {
    H264Depacketizer d;
    bool done = false;
    for (int i = 0; i < 5; i++) {
      bool skip = false;
      for (int x : drop) skip = skip || x == i;
      if (!skip && d.push(packets[size_t(i)].bytes.data(), packets[size_t(i)].bytes.size(), out)) done = true;
    }
    return done;
  };
  DepacketizedFrame out;
  CHECK(run({}, out) && out.complete && out.nal_units == 4 && out.keyframe);
  // A middle FU-A piece lost: the IDR unit is gone, SPS, PPS and the slice stay.
  CHECK(run({2}, out));
  CHECK(!out.complete);
  CHECK_EQ(out.nal_units, 3);
  CHECK(!out.keyframe);
  // The FIRST piece lost: the rest of that unit cannot be used either.
  CHECK(run({1}, out));
  CHECK(!out.complete);
  CHECK_EQ(out.nal_units, 3);
  // The last FU piece lost (E never comes): same.
  CHECK(run({3}, out));
  CHECK_EQ(out.nal_units, 3);
  // The marker packet lost: the frame never ends.
  CHECK(!run({4}, out));
  // ...until a packet of the next frame (new timestamp) arrives: dropped, counted.
  H264Depacketizer d;
  DepacketizedFrame g;
  for (int i = 0; i < 4; i++) d.push(packets[size_t(i)].bytes.data(), packets[size_t(i)].bytes.size(), g);
  Bytes next = packets[5].bytes;
  next[7] ^= 1;  // a different timestamp
  d.push(next.data(), next.size(), g);
  CHECK_EQ(d.frames_dropped(), uint64_t(1));
  // Garbage is counted, not crashed on.
  uint8_t junk[3] = {1, 2, 3};
  CHECK(!d.push(junk, sizeof junk, g));
  CHECK_EQ(d.bad_packets(), uint64_t(1));
}

TEST(rtp_srtp_while_copying_equals_two_passes_and_decrypts) {
  std::vector<media::FramePtr> frames = frames_of(file("h264_baseline_320x180.h264"));
  // The shared frames must not change: keep a copy to compare.
  Bytes before;
  for (auto& f : frames) before.insert(before.end(), f->data.begin(), f->data.end());

  auto run = [&](VideoSender::Encryption e) {
    srtp::Sender tx;
    CHECK(tx.set_keys(srtp::kProfileAes128CmSha1_80, kKey, 16, kSalt, 14));
    VideoSender::Config cfg;
    cfg.ssrc = 0xcafe0001;
    cfg.first_sequence = 1000;
    cfg.first_timestamp = 5000;
    cfg.max_payload = 400;
    cfg.srtp = &tx;
    cfg.encryption = e;
    return send_all(cfg, frames);
  };
  std::vector<Packet> plain = run(VideoSender::Encryption::None);
  std::vector<Packet> two = run(VideoSender::Encryption::TwoPass);
  std::vector<Packet> one = run(VideoSender::Encryption::OnePass);
  CHECK_EQ(two.size(), plain.size());
  CHECK_EQ(one.size(), plain.size());
  if (one.size() != plain.size() || two.size() != plain.size()) return;
  int differ = 0, bad = 0;
  srtp::Receiver rx;
  CHECK(rx.set_keys(srtp::kProfileAes128CmSha1_80, kKey, 16, kSalt, 14));
  for (size_t i = 0; i < plain.size(); i++) {
    if (one[i].bytes != two[i].bytes) differ++;               // one pass = two passes, byte for byte
    if (one[i].bytes.size() != plain[i].bytes.size() + 10) bad++;  // + the 10-byte tag
    Bytes q = one[i].bytes;
    if (rx.unprotect_rtp(q) != srtp::Status::Ok || q != plain[i].bytes) bad++;  // decrypts to the plain packet
  }
  CHECK_EQ(differ, 0);
  CHECK_EQ(bad, 0);
  // The header is readable in the clear, the payload is not.
  CHECK(std::equal(one[0].bytes.begin(), one[0].bytes.begin() + 12, plain[0].bytes.begin()));
  CHECK(!std::equal(one[0].bytes.begin() + 12, one[0].bytes.begin() + 40, plain[0].bytes.begin() + 12));
  Bytes after;
  for (auto& f : frames) after.insert(after.end(), f->data.begin(), f->data.end());
  CHECK(before == after);  // nobody wrote into the shared frames
}

TEST(rtp_pcap_records_read_back) {
  std::vector<media::FramePtr> frames = frames_of(file("h264_baseline_320x180.h264"));
  const uint8_t a[4] = {192, 168, 0, 2}, b[4] = {192, 168, 0, 3};
  Bytes pcap = PcapWriter::file_header();
  CHECK_EQ(pcap.size(), size_t(24));
  std::vector<Bytes> sent;
  VideoSender s(VideoSender::Config(), [&](const uint8_t* p, size_t len, const media::Frame& f, bool) {
    Bytes r = PcapWriter::record(f.capture_us + int64_t(sent.size()), a, 5004, b, 5004, p, len);
    pcap.insert(pcap.end(), r.begin(), r.end());
    sent.emplace_back(p, p + len);
  });
  for (auto& f : frames) s.on_frame(f);
  // The IPv4 header checksum of the first record verifies (sums to 0xffff).
  const uint8_t* ip = pcap.data() + 24 + 16;
  uint32_t sum = 0;
  for (int i = 0; i < 20; i += 2) sum += uint32_t(ip[i] << 8 | ip[i + 1]);
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  CHECK_EQ(sum, uint32_t(0xffff));
  std::vector<PcapUdp> got;
  std::string err;
  CHECK(read_pcap_udp(pcap, got, &err));
  CHECK_EQ(got.size(), sent.size());
  bool same = got.size() == sent.size();
  for (size_t i = 0; same && i < got.size(); i++) same = got[i].payload == sent[i] && got[i].dst_port == 5004;
  CHECK(same);
  CHECK_EQ(got[0].time_us, frames[0]->capture_us);
  Bytes cut(pcap.begin(), pcap.begin() + 30);
  got.clear();
  CHECK(read_pcap_udp(cut, got, &err));  // a cut-off last record: what came before is kept
  Bytes junk(40, 7);
  CHECK(!read_pcap_udp(junk, got, &err));
}

TEST(rtp_speed_of_packetising_and_encrypting) {
  // Not a pass/fail limit: numbers to watch. One 150 kB keyframe slice (a
  // 1080p IDR at 4 Mbit/s, Step 29) per frame, ~128 packets.
  media::FramePtr f = frame_with({{7, 20}, {8, 5}, {5, 150000}});
  auto rate = [&](VideoSender::Encryption e) {
    srtp::Sender tx;
    tx.set_keys(srtp::kProfileAes128CmSha1_80, kKey, 16, kSalt, 14);
    VideoSender::Config cfg;
    cfg.srtp = &tx;
    cfg.encryption = e;
    cfg.first_sequence = 0;
    size_t packets = 0;
    VideoSender s(cfg, [&](const uint8_t*, size_t, const media::Frame&, bool) { packets++; });
    int64_t t0 = platform::now_us();
    int frames = 0;
    while (platform::now_us() - t0 < 200000 && frames < 400) {
      s.on_frame(f);
      frames++;
    }
    double secs = (platform::now_us() - t0) / 1e6;
    CHECK_EQ(s.errors(), uint64_t(0));
    return packets / secs;
  };
  double none = rate(VideoSender::Encryption::None);
  double two = rate(VideoSender::Encryption::TwoPass);
  double one = rate(VideoSender::Encryption::OnePass);
  std::printf("      rtp: 1200-byte packets per second: plain %.0f, SRTP two passes %.0f, SRTP one pass %.0f"
              " (%.1f / %.1f / %.1f Mbit/s)\n",
              none, two, one, none * 1200 * 8 / 1e6, two * 1200 * 8 / 1e6, one * 1200 * 8 / 1e6);
  CHECK(none > 0 && two > 0 && one > 0);
}

TEST(rtp_depacketizer_survives_damaged_and_random_packets) {
  // Received packets are untrusted (video receive, B2). Real packets with
  // bytes changed or cut short, and pure noise behind a valid header: the
  // depacketiser must report, never read out of bounds (run under ASan).
  std::vector<media::FramePtr> frames = frames_of(file("h264_baseline_320x180.h264"));
  VideoSender::Config cfg;
  cfg.max_payload = 120;
  std::vector<Packet> packets = send_all(cfg, frames);
  uint32_t seed = 99;
  auto rnd = [&] { return seed = seed * 1664525 + 1013904223, seed >> 8; };
  H264Depacketizer d;
  DepacketizedFrame out;
  size_t frames_out = 0, bytes_out = 0;
  for (int i = 0; i < 3000; i++) {
    Bytes p = packets[rnd() % packets.size()].bytes;
    switch (rnd() % 3) {
      case 0:  // change a few payload bytes (sizes, FU headers ...)
        for (int k = 0; k < 3; k++) p[12 + rnd() % (p.size() - 12)] = uint8_t(rnd());
        break;
      case 1:  // cut it short
        p.resize(12 + rnd() % (p.size() - 11));
        break;
      default:  // noise behind the header
        for (size_t k = 12; k < p.size(); k++) p[k] = uint8_t(rnd());
    }
    if (d.push(p.data(), p.size(), out)) {
      frames_out++;
      bytes_out += out.annex_b.size();
    }
  }
  CHECK(d.bad_packets() > 0);  // the damage was noticed
  CHECK(bytes_out < 3000 * 1200 * 2);  // and nothing grew without bound
  (void)frames_out;
}

TEST(rtp_depacketizer_refuses_a_frame_that_never_ends) {
  // FU-A pieces without an end bit and without a marker, one timestamp:
  // refused at kMaxFrameBytes instead of growing forever.
  Bytes p(12 + 1102, 0x11);
  Header h;
  h.payload_type = 96;
  h.timestamp = 1;
  p[12] = 0x7c;        // FU-A
  p[13] = 0x80 | 5;    // S, IDR
  H264Depacketizer d;
  DepacketizedFrame out;
  for (uint32_t i = 0; i < 5000; i++) {
    h.sequence = uint16_t(i);
    write_header(h, p.data());
    d.push(p.data(), p.size(), out);
    p[13] = 5;  // later pieces: neither S nor E
  }
  CHECK(d.frames_dropped() >= 1);
  CHECK(d.last_error().find("kMaxFrameBytes") != std::string::npos);
}
