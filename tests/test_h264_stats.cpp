// Step 29 — stream statistics: RTP packet counts (RFC 6184), bitrate windows,
// keyframe spikes, reordering.
//
// Packet counts are checked against the arithmetic of RFC 6184 at the exact
// boundaries; the stream numbers against the x264 test streams (whose frame
// sizes and order Step 27 already checked against ffprobe) and against our
// own encoder (Step 28), whose output sizes are known exactly.

#include <string>
#include <vector>

#include "h264/access_unit.h"
#include "h264/pcm_encoder.h"
#include "h264/stats.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::h264;

namespace {

Bytes file(const char* name) {
  std::string s = test_data(name);
  return Bytes(s.begin(), s.end());
}

}  // namespace

TEST(h264_stats_single_and_fragmented_packets) {
  // A unit exactly at the limit still fits one packet; one byte more needs
  // FU-A: (size - 1) bytes of data in pieces of (limit - 2).
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{1178}).single, 1);
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{1178}).total(), 1);
  Packets p = count_rtp_packets(std::vector<size_t>{1179});
  CHECK_EQ(p.single, 0);
  CHECK_EQ(p.fu_a, 2);  // 1178 data bytes, 1176 per fragment
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{1177}).total(), 1);
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{1 + 1176 * 3}).fu_a, 3);  // exactly 3 full fragments
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{2 + 1176 * 3}).fu_a, 4);  // one byte into a 4th
  // A 100 kB keyframe slice: ceil(99999 / 1176) = 86 packets, all at once.
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{100000}).fu_a, 86);
}

TEST(h264_stats_small_units_share_a_stap_a) {
  // SPS (20) + PPS (5) + a small slice (300): 1 + (2+20) + (2+5) + (2+300) =
  // 330 bytes, one STAP-A.
  Packets p = count_rtp_packets(std::vector<size_t>{20, 5, 300});
  CHECK_EQ(p.stap_a, 1);
  CHECK_EQ(p.total(), 1);
  // SPS + PPS before a big IDR slice: the parameter sets share one STAP-A,
  // the slice is fragmented (what a WebRTC keyframe looks like on the wire).
  p = count_rtp_packets(std::vector<size_t>{20, 5, 5000});
  CHECK_EQ(p.stap_a, 1);
  CHECK_EQ(p.fu_a, 5);  // 4999 / 1176 -> 5
  // Units that fit only alone: 1 + 2 + 1176 = 1179 > 1178, so 1176 goes plain.
  p = count_rtp_packets(std::vector<size_t>{1176});
  CHECK_EQ(p.single, 1);
  // Two units that do not fit together: two single packets, no STAP-A.
  p = count_rtp_packets(std::vector<size_t>{700, 700});
  CHECK_EQ(p.single, 2);
  CHECK_EQ(p.stap_a, 0);
  // The STAP-A is closed when the next unit does not fit and a new one opens:
  // 1 + 3*(2+380) = 1147 fits, a 4th 380 would not.
  p = count_rtp_packets(std::vector<size_t>{380, 380, 380, 380, 380});
  CHECK_EQ(p.stap_a, 2);
  CHECK_EQ(p.total(), 2);
  // A smaller limit (a tunnel with a small MTU) means more packets.
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{5000}, 500).fu_a, 11);  // 4999 / 498
}

TEST(h264_stats_baseline_stream) {
  // x264, Constrained Baseline 320x180, 30 frames, IDR every 10, no B-frames.
  Bytes d = file("h264_baseline_320x180.h264");
  Stream s = analyze(d.data(), d.size());
  StreamStats st = stream_stats(s);
  CHECK_EQ(st.frames.size(), size_t(30));
  CHECK_EQ(st.keyframes, 3);
  CHECK(st.keyframe_interval == 10.0);
  CHECK_EQ(st.reorder_frames, 0);
  CHECK_EQ(st.max_slices, 1);
  CHECK(st.fps > 29.9 && st.fps < 30.1);  // from the SPS's VUI
  CHECK(st.seconds > 0.99 && st.seconds < 1.01);

  size_t total = 0, largest = 0;
  for (const FrameStats& f : st.frames) {
    total += f.bytes;
    if (f.bytes > largest) largest = f.bytes;
  }
  CHECK_EQ(st.bytes, total);
  CHECK_EQ(st.largest_frame, largest);
  CHECK(st.frames[0].idr && st.frames[10].idr && st.frames[20].idr && !st.frames[1].idr);
  // One second of video: the 1-second window is the whole stream.
  CHECK(st.peak_kbps == st.avg_kbps);
  CHECK(st.avg_kbps > total * 8 / 1000.0 * 0.99 && st.avg_kbps < total * 8 / 1000.0 * 1.01);
  // Keyframes are much bigger than the P-frames between them.
  CHECK(st.keyframe_ratio() > 2);
  // The first keyframe (h264_info --nals): SPS 25 + PPS 5 + x264's SEI 562
  // share a STAP-A (1 + 27 + 7 + 564 = 599 bytes); the 2475-byte IDR slice
  // goes in ceil(2474 / 1176) = 3 FU-As. 4 packets, the biggest burst here; a
  // P-frame of ~150 bytes is one packet.
  CHECK_EQ(st.frames[0].packets.stap_a, 1);
  CHECK_EQ(st.frames[0].packets.fu_a, 3);
  CHECK_EQ(st.frames[1].packets.single, 1);
  CHECK_EQ(st.frames[1].packets.total(), 1);
  CHECK_EQ(st.max_packets, 4);
}

TEST(h264_stats_b_frames_are_held_back) {
  // x264 Main with B-frames: decoding IPBB..., display IBBP...; the decoder
  // must hold frames back. The baseline stream above holds none.
  Bytes d = file("h264_main_bframes.h264");
  Stream s = analyze(d.data(), d.size());
  StreamStats st = stream_stats(s);
  CHECK_EQ(st.frames.size(), size_t(12));
  CHECK(st.reorder_frames >= 1);
  CHECK(st.fps > 24.9 && st.fps < 25.1);
  // At most what the SPS promises (x264 writes max_num_reorder_frames).
  int promised = s.params.sps.begin()->second.vui.max_num_reorder_frames;
  if (promised >= 0) CHECK(st.reorder_frames <= promised);
}

TEST(h264_stats_our_encoder_known_sizes) {
  // Step 28's encoder: a still picture. Frame 0 is the keyframe (I_PCM, about
  // 384 bytes per macroblock); the rest are fully skipped P-frames of a few
  // bytes. Every number below follows from that.
  EncoderConfig cfg;
  cfg.width = 64;
  cfg.height = 48;
  cfg.keyframe_interval = 8;
  PcmEncoder enc(cfg);
  CHECK(enc.ok());
  std::vector<uint8_t> y(64 * 48, 0x80), uv(32 * 24, 0x80);
  Picture pic{64, 48, y.data(), uv.data(), uv.data(), 64, 32};
  Bytes stream;
  for (int i = 0; i < 24; i++) {
    Bytes f = enc.encode(pic);
    stream.insert(stream.end(), f.begin(), f.end());
  }
  Stream s = analyze(stream.data(), stream.size());
  CHECK(s.errors.empty());
  StreamStats st = stream_stats(s, kDefaultRtpPayload, 8);  // pretend 8 frames/s: 3 one-second windows
  CHECK_EQ(st.frames.size(), size_t(24));
  CHECK_EQ(st.keyframes, 3);
  CHECK(st.keyframe_interval == 8.0);
  CHECK_EQ(st.reorder_frames, 0);
  CHECK(st.avg_keyframe > 12 * 384);  // 12 macroblocks of raw pixels
  CHECK(st.avg_other < 16);           // "nothing changed"
  CHECK(st.keyframe_ratio() > 300);
  // Each window of 8 frames holds exactly one keyframe, so peak = average.
  CHECK(st.peak_kbps > st.avg_kbps * 0.99 && st.peak_kbps < st.avg_kbps * 1.01);
  // The keyframe: SPS + PPS in a STAP-A, the ~4.6 kB IDR slice in FU-As; a
  // skipped frame: one tiny single-NAL packet.
  CHECK_EQ(st.frames[0].packets.stap_a, 1);
  CHECK_EQ(st.frames[0].packets.fu_a, 4);
  CHECK_EQ(st.frames[1].packets.total(), 1);
  CHECK_EQ(st.frames[1].packets.single, 1);
  CHECK_EQ(st.max_packets, 5);
}

TEST(h264_stats_empty_and_odd_input) {
  Stream empty;
  StreamStats st = stream_stats(empty);
  CHECK_EQ(st.frames.size(), size_t(0));
  CHECK(st.avg_kbps == 0);
  CHECK(st.fps == 30);  // no SPS: the default
  // A limit too small for any packet is raised to the minimum, never divides by zero.
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{10}, 0).fu_a, 9);  // 9 data bytes, 1 per fragment
  CHECK_EQ(count_rtp_packets(std::vector<size_t>{0, 0}).total(), 0);
}
