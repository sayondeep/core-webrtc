// rtp_pcap — Step 30b: H.264 frames -> RTP packets -> a .pcap file for Wireshark.
//
//   ./build/rtp_pcap out.pcap                        our encoder (Step 28), 320x180, 90 frames
//   ./build/rtp_pcap --file clip.h264 out.pcap       the frames of an .h264 file
//   ./build/rtp_pcap --srtp out.pcap                 SRTP-encrypted (headers readable, payloads not)
//   ./build/rtp_pcap --payload 500 out.pcap          smaller packets: more FU-As
//   ./build/rtp_pcap --rebuilt back.h264 out.pcap    also write the depacketized frames (ffplay back.h264)
//
// Then the file is read back, decrypted if needed, and depacketized: every
// NAL unit must come back exactly as it was sent. One line per frame shows
// how it was packed.
//
// In Wireshark (brew install --cask wireshark):
//   1. open out.pcap
//   2. Analyze → Decode As… → UDP port 5004 → RTP
//   3. Preferences → Protocols → H.264 → dynamic payload types: 96
// Each packet then reads RTP → H.264 → "FU-A", "STAP-A" or a NAL unit, with
// the S/E bits, NAL types and the marker. Telephony → RTP → RTP Streams lists
// the stream: SSRC, packets, lost (0), sequence errors (0).

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "h264/access_unit.h"
#include "h264/pcm_encoder.h"
#include "media/frame.h"
#include "rtp/h264_depacketizer.h"
#include "rtp/h264_packetizer.h"
#include "rtp/pcap.h"
#include "rtp/rtp.h"
#include "rtp/video_sender.h"
#include "srtp/srtp.h"
#include "video/pattern.h"

using namespace wr;
using namespace wr::rtp;

namespace {

bool read_file(const std::string& path, Bytes& out) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  uint8_t buf[65536];
  for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) out.insert(out.end(), buf, buf + n);
  std::fclose(f);
  return true;
}

std::vector<Bytes> nals_of(const Bytes& annex_b) {
  std::vector<Bytes> v;
  for (const h264::NalUnit& n : h264::split_annex_b(annex_b.data(), annex_b.size()))
    if (n.size && n.type() != h264::kNalAud) v.emplace_back(n.data, n.data + n.size);
  return v;
}

}  // namespace

int main(int argc, char** argv) {
  std::string input, out_path, rebuilt_path;
  bool use_srtp = false;
  size_t max_payload = h264::kDefaultRtpPayload;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--file" && i + 1 < argc) input = argv[++i];
    else if (a == "--srtp") use_srtp = true;
    else if (a == "--payload" && i + 1 < argc) max_payload = size_t(std::atol(argv[++i]));
    else if (a == "--rebuilt" && i + 1 < argc) rebuilt_path = argv[++i];
    else if (a[0] != '-' && out_path.empty()) out_path = a;
    else return std::printf("usage: rtp_pcap [--file clip.h264] [--srtp] [--payload N] [--rebuilt back.h264] out.pcap\n"), 1;
  }
  if (out_path.empty() || max_payload < 3)
    return std::printf("usage: rtp_pcap [--file clip.h264] [--srtp] [--payload N] [--rebuilt back.h264] out.pcap\n"), 1;

  // ---- The frames, stamped 1/fps apart as if captured live.
  std::vector<media::FramePtr> frames;
  double fps = 30;
  if (!input.empty()) {
    Bytes data;
    if (!read_file(input, data)) return std::printf("cannot read %s\n", input.c_str()), 1;
    h264::Stream s = h264::analyze(data.data(), data.size());
    if (!s.params.sps.empty() && s.params.sps.begin()->second.frame_rate() > 0)
      fps = s.params.sps.begin()->second.frame_rate();
    uint32_t n = 0;
    for (const h264::AccessUnit& au : s.units) {
      if (!au.has_picture()) continue;
      Bytes b(data.begin() + long(au.offset), data.begin() + long(au.offset + au.size));
      frames.push_back(media::make_h264_frame(std::move(b), int64_t(n * 1e6 / fps), n));
      n++;
    }
    std::printf("source: %s, %zu frames at %.2f frames/s\n", input.c_str(), frames.size(), fps);
  } else {
    h264::EncoderConfig cfg;
    cfg.width = 320;
    cfg.height = 180;
    h264::PcmEncoder enc(cfg);
    for (uint32_t n = 0; n < 90; n++) {
      video::Frame f = video::test_pattern(320, 180, int(n));
      h264::Picture pic{f.width, f.height, f.y.data(), f.u.data(), f.v.data(), f.width, f.cw()};
      frames.push_back(media::make_h264_frame(enc.encode(pic), int64_t(n * 1e6 / fps), n));
    }
    std::printf("source: our encoder (Step 28), 320x180, 90 frames at 30 frames/s\n");
  }
  if (frames.empty()) return std::printf("no frames\n"), 1;

  // ---- Packetize (and encrypt) into the .pcap. Fixed demo keys: this is a
  // file to look at, not a secret.
  uint8_t key[16], salt[14];
  for (int i = 0; i < 16; i++) key[i] = uint8_t(0x10 + i);
  for (int i = 0; i < 14; i++) salt[i] = uint8_t(0xa0 + i);
  srtp::Sender tx;
  if (use_srtp) tx.set_keys(srtp::kProfileAes128CmSha1_80, key, 16, salt, 14);

  PcapWriter pcap;
  if (!pcap.open(out_path)) return std::printf("cannot write %s\n", out_path.c_str()), 1;
  const uint8_t camera[4] = {192, 168, 1, 10}, viewer[4] = {192, 168, 1, 20};
  VideoSender::Config cfg;
  cfg.max_payload = max_payload;
  cfg.srtp = use_srtp ? &tx : nullptr;
  cfg.encryption = use_srtp ? VideoSender::Encryption::OnePass : VideoSender::Encryption::None;

  struct PerFrame {
    int single = 0, stap = 0, fu = 0;
    size_t bytes = 0;
  };
  std::vector<PerFrame> per(frames.size());
  size_t current = 0, in_frame = 0;
  H264Packetizer kinds(max_payload);  // a second packetiser only to label the packets in the table
  RtpPayload label;
  VideoSender sender(cfg, [&](const uint8_t* p, size_t len, const media::Frame& f, bool last) {
    if (in_frame == 0) kinds.begin(f);
    kinds.next(label);
    PerFrame& pf = per[current];
    (label.kind == PayloadKind::Single ? pf.single : label.kind == PayloadKind::StapA ? pf.stap : pf.fu)++;
    pf.bytes += len;
    // No pacing yet (Step 31): a frame's packets leave together, 1 µs apart here.
    pcap.write_udp(f.capture_us + int64_t(in_frame), camera, 5004, viewer, 5004, p, len);
    in_frame++;
    if (last) {
      current++;
      in_frame = 0;
    }
  });
  for (const media::FramePtr& f : frames) sender.on_frame(f);
  pcap.close();

  std::printf("RTP: SSRC %08x, payload type 96, payload at most %zu bytes%s\n\n", sender.ssrc(), max_payload,
              use_srtp ? ", SRTP AES128_CM_HMAC_SHA1_80 (encrypted while copied out of the frame)" : "");
  std::printf("  frame  type   bytes  packets  single STAP-A  FU-A   on the wire\n");
  size_t frame_bytes = 0;
  for (size_t i = 0; i < frames.size(); i++) {
    const PerFrame& pf = per[i];
    frame_bytes += frames[i]->data.size();
    if (i < 4 || frames[i]->keyframe || i + 1 == frames.size())
      std::printf("  %5zu  %-4s %7zu  %7d  %6d %6d %5d  %7zu\n", i, frames[i]->keyframe ? "IDR" : "P",
                  frames[i]->data.size(), pf.single + pf.stap + pf.fu, pf.single, pf.stap, pf.fu, pf.bytes);
    else if (i == 4)
      std::printf("    ...\n");
  }
  double overhead = 100.0 * (double(sender.bytes()) - double(frame_bytes)) / double(frame_bytes);
  std::printf("\n%zu frames, %llu packets, %zu bytes of H.264 -> %llu bytes of %s (%+.1f %%: headers%s, minus start codes)\n",
              frames.size(), (unsigned long long)sender.packets(), frame_bytes, (unsigned long long)sender.bytes(),
              use_srtp ? "SRTP" : "RTP", overhead, use_srtp ? ", tags" : "");

  // ---- Read the file back and rebuild every frame.
  Bytes file;
  std::vector<PcapUdp> udp;
  std::string err;
  if (!read_file(out_path, file) || !read_pcap_udp(file, udp, &err))
    return std::printf("cannot read back %s: %s\n", out_path.c_str(), err.c_str()), 1;
  srtp::Receiver rx;
  if (use_srtp) rx.set_keys(srtp::kProfileAes128CmSha1_80, key, 16, salt, 14);
  H264Depacketizer d;
  std::vector<DepacketizedFrame> back;
  int auth_failures = 0;
  for (PcapUdp& u : udp) {
    if (use_srtp && rx.unprotect_rtp(u.payload) != srtp::Status::Ok) {
      auth_failures++;
      continue;
    }
    DepacketizedFrame f;
    if (d.push(u.payload.data(), u.payload.size(), f)) back.push_back(std::move(f));
  }
  int wrong = 0;
  for (size_t i = 0; i < frames.size(); i++)
    if (i >= back.size() || !back[i].complete || nals_of(back[i].annex_b) != nals_of(frames[i]->data)) wrong++;
  std::printf("read back: %zu packets%s, %zu frames rebuilt, %d differ from what was sent%s\n", udp.size(),
              use_srtp ? (auth_failures ? " (SOME FAILED THE SRTP TAG)" : ", all decrypted and authenticated") : "",
              back.size(), wrong, wrong == 0 && back.size() == frames.size() ? ": identical" : "");
  if (!rebuilt_path.empty()) {
    FILE* f = std::fopen(rebuilt_path.c_str(), "wb");
    if (f) {
      for (const DepacketizedFrame& b : back) std::fwrite(b.annex_b.data(), 1, b.annex_b.size(), f);
      std::fclose(f);
      std::printf("wrote the rebuilt frames to %s\n", rebuilt_path.c_str());
    }
  }
  std::printf("\nWireshark: open %s, Decode As UDP 5004 -> RTP, H.264 dynamic payload type 96%s\n", out_path.c_str(),
              use_srtp ? " (the payloads stay unreadable: they are encrypted)" : "");
  return wrong == 0 && auth_failures == 0 && back.size() == frames.size() ? 0 : 2;
}
