// sdp_dump — Step 13: read an SDP and print what the parser understood.
//
//   ./build/sdp_dump tests/data/chrome_offer.sdp     a saved Chrome offer
//   pbpaste | ./build/sdp_dump                       an SDP from the clipboard
//                                                    (call.html: "show SDP" -> "copy SDP")
//
// Reading the output next to the raw text is the exercise: every line of the
// summary comes from one or more "a=" lines of the SDP.

#include <cstdio>
#include <cstdlib>
#include <string>

#include "sdp/sdp.h"

using namespace wr;

// H.264 profile-level-id is three bytes in hex (RFC 6184 §8.1):
//   profile_idc | constraint flags | level_idc        e.g. 42 e0 1f
static std::string describe_h264_profile(const std::string& plid) {
  if (plid.size() != 6) return "";
  unsigned long v = std::strtoul(plid.c_str(), nullptr, 16);
  unsigned profile = (v >> 16) & 0xff, flags = (v >> 8) & 0xff, level = v & 0xff;
  std::string name = profile == 0x42 ? ((flags & 0x40) ? "Constrained Baseline" : "Baseline")
                   : profile == 0x4d ? "Main"
                   : profile == 0x64 ? "High"
                   : profile == 0xf4 ? "High 4:4:4"
                   : "profile " + std::to_string(profile);
  return name + ", level " + std::to_string(level / 10) + "." + std::to_string(level % 10);
}

static void print_codecs(const sdp::Media& m) {
  std::printf("     codecs, in order of preference:\n");
  for (const sdp::Codec& c : m.codecs) {
    if (c.is("rtx")) continue;  // shown next to the codec it retransmits
    std::string line = c.name.empty() ? "(no rtpmap)" : c.name + "/" + std::to_string(c.clock_rate);
    if (c.channels) line += "/" + std::to_string(c.channels);
    std::printf("       %3d  %-18s", c.payload_type, line.c_str());

    // Is there an "rtx" payload type whose apt= points at this one?
    for (const sdp::Codec& r : m.codecs)
      if (r.is("rtx") && r.fmtp_param("apt") == std::to_string(c.payload_type))
        std::printf(" rtx=%d", r.payload_type);

    if (c.is("H264")) {
      std::printf("  packetization-mode=%s  %s (%s)", c.fmtp_param("packetization-mode").c_str(),
                  c.fmtp_param("profile-level-id").c_str(),
                  describe_h264_profile(c.fmtp_param("profile-level-id")).c_str());
    } else if (!c.fmtp.empty()) {
      std::printf("  %s", c.fmtp.c_str());
    }
    std::printf("\n");
    if (!c.rtcp_fb.empty()) {
      std::printf("            feedback:");
      for (const std::string& fb : c.rtcp_fb) std::printf(" [%s]", fb.c_str());
      std::printf("\n");
    }
  }
}

int main(int argc, char** argv) {
  // Read the whole input: a file, or stdin.
  std::FILE* in = argc > 1 ? std::fopen(argv[1], "rb") : stdin;
  if (!in) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  std::string text;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, in)) > 0) text.append(buf, n);
  if (in != stdin) std::fclose(in);

  std::string error;
  auto parsed = sdp::parse(text, &error);
  if (!parsed) {
    std::fprintf(stderr, "not a valid SDP: %s\n", error.c_str());
    return 1;
  }
  const sdp::Session& s = *parsed;

  std::printf("SDP: %zu bytes, %zu media section(s)\n", text.size(), s.media.size());
  std::printf("session  id %s  version %s\n", s.origin.session_id.c_str(), s.origin.session_version.c_str());
  std::printf("         BUNDLE:");
  for (const std::string& mid : s.bundle) std::printf(" %s", mid.c_str());
  std::printf("%s\n", s.bundle.empty() ? " (none: every media section has its own transport)"
                                       : "   <- these share one ICE + DTLS transport");

  for (size_t i = 0; i < s.media.size(); i++) {
    const sdp::Media& m = s.media[i];
    // Direction only means something for RTP media (a data channel is always two-way).
    std::printf("\nm[%zu] %s  mid=%s  %s%s\n", i, m.kind.c_str(), m.mid.c_str(),
                m.codecs.empty() ? "" : sdp::to_string(m.direction), m.rejected() ? "  REJECTED (port 0)" : "");
    std::printf("     protocol %s  port %u\n", m.protocol.c_str(), m.port);
    std::printf("     ICE   ufrag %s  pwd %s\n", m.ice_ufrag.c_str(), m.ice_pwd.c_str());
    std::printf("     DTLS  setup %s  fingerprint %s %s\n", sdp::to_string(m.setup), m.fingerprint.algorithm.c_str(),
                to_hex(m.fingerprint.digest.data(), m.fingerprint.digest.size()).c_str());
    if (!m.codecs.empty()) {
      std::printf("     rtcp-mux %s  rtcp-rsize %s\n", m.rtcp_mux ? "yes" : "no", m.rtcp_rsize ? "yes" : "no");
      print_codecs(m);
    } else {
      std::printf("     formats:");
      for (const std::string& f : m.formats) std::printf(" %s", f.c_str());
      if (const std::string* port = m.attr("sctp-port")) std::printf("   sctp-port %s", port->c_str());
      std::printf("\n");
    }
    if (!m.extensions.empty()) {
      std::printf("     RTP header extensions:\n");
      for (const sdp::Extension& e : m.extensions) std::printf("       %2d  %s\n", e.id, e.uri.c_str());
    }
    for (const sdp::Ssrc& ssrc : m.ssrcs) std::printf("     ssrc %u  cname %s\n", ssrc.id, ssrc.cname.c_str());
    for (const sdp::SsrcGroup& g : m.ssrc_groups) {
      std::printf("     ssrc-group %s:", g.semantics.c_str());
      for (uint32_t id : g.ssrcs) std::printf(" %u", id);
      std::printf("%s\n", g.semantics == "FID" ? "   (media, retransmission)" : "");
    }
    for (const sdp::Rid& r : m.rids)
      std::printf("     rid %s %s %s\n", r.id.c_str(), r.send ? "send" : "recv", r.params.c_str());
  }
  return 0;
}
