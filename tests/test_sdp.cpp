// SDP parser tests: a real Chrome offer (tests/data/chrome_offer.sdp — audio,
// video and a data channel in one BUNDLE) plus small hand-written cases.

#include <string>

#include "sdp/sdp.h"
#include "test.h"
#include "test_data.h"

using namespace wr;

// The smallest SDP a WebRTC peer could send: one video section.
static const char* kSmall =
    "v=0\r\n"
    "o=- 123 2 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=group:BUNDLE 0\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=ice-ufrag:abcd\r\n"
    "a=ice-pwd:0123456789012345678901\r\n"
    "a=fingerprint:sha-256 00:01:02:03:04:05:06:07:08:09:0A:0B:0C:0D:0E:0F:10:11:12:13:14:15:16:17:18:19:1A:1B:1C:1D:1E:1F\r\n"
    "a=setup:actpass\r\n"
    "a=mid:0\r\n"
    "a=sendonly\r\n"
    "a=rtcp-mux\r\n"
    "a=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
    "a=rtcp-fb:96 nack\r\n"
    "a=rtcp-fb:96 nack pli\r\n"
    "a=rtpmap:97 rtx/90000\r\n"
    "a=fmtp:97 apt=96\r\n";

static std::string replaced(std::string s, const std::string& from, const std::string& to) {
  size_t at = s.find(from);
  if (at != std::string::npos) s.replace(at, from.size(), to);
  return s;
}

TEST(sdp_parses_a_small_video_offer) {
  auto s = sdp::parse(kSmall);
  CHECK(s.has_value());
  CHECK_EQ(s->origin.session_id, std::string("123"));
  CHECK_EQ(int(s->bundle.size()), 1);
  CHECK_EQ(int(s->media.size()), 1);

  const sdp::Media& m = s->media[0];
  CHECK_EQ(m.kind, std::string("video"));
  CHECK_EQ(int(m.port), 9);
  CHECK_EQ(m.protocol, std::string("UDP/TLS/RTP/SAVPF"));
  CHECK_EQ(m.mid, std::string("0"));
  CHECK(m.direction == sdp::Direction::SendOnly);
  CHECK_EQ(m.ice_ufrag, std::string("abcd"));
  CHECK_EQ(m.ice_pwd, std::string("0123456789012345678901"));
  CHECK(m.setup == sdp::Setup::ActPass);
  CHECK(m.rtcp_mux);
  CHECK(!m.rtcp_rsize);
  CHECK_EQ(m.fingerprint.algorithm, std::string("sha-256"));
  CHECK_EQ(int(m.fingerprint.digest.size()), 32);
  CHECK_EQ(int(m.fingerprint.digest[31]), 0x1f);

  CHECK_EQ(int(m.codecs.size()), 2);
  const sdp::Codec* h264 = m.codec(96);
  CHECK(h264 != nullptr);
  CHECK(h264->is("h264"));
  CHECK_EQ(int(h264->clock_rate), 90000);
  CHECK_EQ(h264->fmtp_param("packetization-mode"), std::string("1"));
  CHECK_EQ(h264->fmtp_param("profile-level-id"), std::string("42e01f"));
  CHECK_EQ(h264->fmtp_param("mode"), std::string(""));  // not a suffix match
  CHECK_EQ(int(h264->rtcp_fb.size()), 2);
  CHECK_EQ(h264->rtcp_fb[1], std::string("nack pli"));
  CHECK_EQ(m.codec(97)->fmtp_param("apt"), std::string("96"));  // 97 retransmits 96
}

TEST(sdp_accepts_bare_lf_line_endings) {
  std::string lf;
  for (const char* p = kSmall; *p; p++)
    if (*p != '\r') lf += *p;
  auto s = sdp::parse(lf);
  CHECK(s.has_value());
  CHECK_EQ(s->media[0].ice_ufrag, std::string("abcd"));
}

TEST(sdp_session_level_credentials_are_inherited) {
  // ICE credentials, fingerprint and setup written once, above the first m= line.
  const char* text =
      "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\n"
      "a=ice-ufrag:sess\r\n"
      "a=ice-pwd:ssssssssssssssssssssss\r\n"
      "a=fingerprint:sha-256 00:01:02:03:04:05:06:07:08:09:0A:0B:0C:0D:0E:0F:10:11:12:13:14:15:16:17:18:19:1A:1B:1C:1D:1E:1F\r\n"
      "a=setup:passive\r\n"
      "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:a\r\na=rtpmap:111 opus/48000/2\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:v\r\na=ice-ufrag:own1\r\na=rtpmap:96 H264/90000\r\n";
  auto s = sdp::parse(text);
  CHECK(s.has_value());
  CHECK_EQ(s->media[0].ice_ufrag, std::string("sess"));
  CHECK_EQ(int(s->media[0].fingerprint.digest.size()), 32);
  CHECK(s->media[0].setup == sdp::Setup::Passive);
  CHECK_EQ(s->media[1].ice_ufrag, std::string("own1"));  // its own value wins
  CHECK_EQ(s->media[1].ice_pwd, std::string("ssssssssssssssssssssss"));
  CHECK_EQ(s->media[0].codecs[0].channels, 2);
  CHECK(s->by_mid("v") == &s->media[1]);
  CHECK(s->by_mid("x") == nullptr);
}

TEST(sdp_static_payload_types_rejected_section_wildcard_feedback_and_rid) {
  const char* text =
      "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\n"
      "m=audio 0 RTP/AVP 0 8\r\n"  // port 0 = rejected; PCMU/PCMA need no rtpmap
      "m=video 9 UDP/TLS/RTP/SAVPF 96 98\r\n"
      "a=rtcp-fb:* transport-cc\r\n"
      "a=rtpmap:96 H264/90000\r\na=rtpmap:98 VP8/90000\r\n"
      "a=rid:hi send max-width=1920;max-height=1080;max-fps=30\r\n"  // RFC 8851
      "a=rid:lo send max-width=640;max-height=360\r\n"
      "a=extmap:4/sendonly urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
      "a=x-something-new:keep me\r\n";
  auto s = sdp::parse(text);
  CHECK(s.has_value());
  CHECK(s->media[0].rejected());
  CHECK(s->media[0].codec(0)->is("PCMU"));
  CHECK(s->media[0].codec(8)->is("PCMA"));

  const sdp::Media& v = s->media[1];
  CHECK(!v.rejected());
  CHECK(v.direction == sdp::Direction::SendRecv);  // the default
  CHECK_EQ(v.codec(96)->rtcp_fb[0], std::string("transport-cc"));
  CHECK_EQ(v.codec(98)->rtcp_fb[0], std::string("transport-cc"));
  CHECK_EQ(int(v.rids.size()), 2);
  CHECK_EQ(v.rids[0].id, std::string("hi"));
  CHECK(v.rids[0].send);
  CHECK_EQ(v.rids[0].params, std::string("max-width=1920;max-height=1080;max-fps=30"));
  CHECK_EQ(v.extensions[0].id, 4);
  CHECK_EQ(v.extensions[0].uri, std::string("urn:ietf:params:rtp-hdrext:sdes:mid"));
  // Unknown attributes are kept, not lost.
  CHECK(v.attr("x-something-new") != nullptr);
  CHECK_EQ(*v.attr("x-something-new"), std::string("keep me"));
}

TEST(sdp_rejects_malformed_input_and_says_where) {
  std::string err;
  CHECK(!sdp::parse("", &err).has_value());
  CHECK(!sdp::parse("hello world", &err).has_value());
  CHECK(!sdp::parse("o=- 1 1 IN IP4 0.0.0.0\r\n", &err).has_value());  // no v=0 first
  CHECK(!sdp::parse("v=1\r\n", &err).has_value());
  CHECK(!sdp::parse("v=0\r\ns=-\r\n", &err).has_value());  // no o=
  CHECK_EQ(err, std::string("missing o= line"));

  CHECK(!sdp::parse(replaced(kSmall, "m=video 9 ", "m=video 99999 "), &err).has_value());
  CHECK_EQ(err, std::string("line 6: bad port in m= line"));
  CHECK(!sdp::parse(replaced(kSmall, " 96 97\r\n", " 96 300\r\n"), &err).has_value());   // payload type > 127
  CHECK(!sdp::parse(replaced(kSmall, "a=ice-ufrag:abcd", "a=ice-ufrag:abc"), &err).has_value());  // too short
  CHECK(!sdp::parse(replaced(kSmall, "a=ice-pwd:0123456789012345678901", "a=ice-pwd:short"), &err).has_value());
  CHECK(!sdp::parse(replaced(kSmall, "1C:1D:1E:1F", "1C:1D:1E"), &err).has_value());      // sha-256 needs 32 bytes
  CHECK(!sdp::parse(replaced(kSmall, "00:01:02", "00:0G:02"), &err).has_value());         // not hex
  CHECK(!sdp::parse(replaced(kSmall, "a=setup:actpass", "a=setup:maybe"), &err).has_value());
  CHECK(!sdp::parse(replaced(kSmall, "H264/90000", "H264/fast"), &err).has_value());
  CHECK_EQ(err, std::string("line 15: bad rtpmap clock rate"));
  CHECK(!sdp::parse(replaced(kSmall, "a=mid:0", "this line has no equals sign"), &err).has_value());

  // Size and count limits.
  std::string many = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\n";
  for (size_t i = 0; i < sdp::kMaxMediaSections + 1; i++) many += "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n";
  CHECK(!sdp::parse(many, &err).has_value());
  CHECK(!sdp::parse(std::string(kSmall) + std::string(sdp::kMaxBytes, 'x'), &err).has_value());
}

// ---- A real offer from Chrome ---------------------------------------------------

TEST(sdp_parses_a_real_chrome_offer) {
  std::string text = test_data("chrome_offer.sdp");
  CHECK(!text.empty());
  std::string err;
  auto s = sdp::parse(text, &err);
  CHECK(s.has_value());
  if (!s) return;

  // Three media sections on one transport.
  CHECK_EQ(int(s->media.size()), 3);
  CHECK_EQ(int(s->bundle.size()), 3);
  const sdp::Media& audio = s->media[0];
  const sdp::Media& video = s->media[1];
  const sdp::Media& data = s->media[2];

  // Same ICE credentials and certificate in all three (that is what BUNDLE means).
  CHECK_EQ(audio.ice_ufrag, std::string("ulhU"));
  CHECK_EQ(video.ice_ufrag, audio.ice_ufrag);
  CHECK_EQ(data.ice_pwd, audio.ice_pwd);
  CHECK(video.fingerprint.digest == audio.fingerprint.digest);
  CHECK_EQ(int(video.fingerprint.digest.size()), 32);
  CHECK(video.setup == sdp::Setup::ActPass);

  // Audio: Opus first, G.711 present without needing its rtpmap.
  CHECK_EQ(audio.kind, std::string("audio"));
  CHECK(audio.direction == sdp::Direction::RecvOnly);
  CHECK(audio.codecs[0].is("opus"));
  CHECK_EQ(int(audio.codecs[0].clock_rate), 48000);
  CHECK_EQ(audio.codecs[0].channels, 2);
  CHECK_EQ(audio.codecs[0].fmtp_param("useinbandfec"), std::string("1"));
  CHECK(audio.codec(0)->is("PCMU"));

  // Video: sendonly, with the H.264 flavour a hardware Baseline encoder produces.
  CHECK(video.direction == sdp::Direction::SendOnly);
  CHECK(video.rtcp_mux);
  CHECK(video.rtcp_rsize);
  CHECK_EQ(video.codecs.size(), video.formats.size());
  const sdp::Codec* h264 = video.codec(108);
  CHECK(h264 != nullptr && h264->is("H264"));
  CHECK_EQ(h264->fmtp_param("profile-level-id"), std::string("42e01f"));
  CHECK_EQ(h264->fmtp_param("packetization-mode"), std::string("1"));
  bool has_pli = false;
  for (const std::string& fb : h264->rtcp_fb) has_pli = has_pli || fb == "nack pli";
  CHECK(has_pli);
  CHECK(video.codec(109)->is("rtx"));
  CHECK_EQ(video.codec(109)->fmtp_param("apt"), std::string("108"));

  // The stream ids that will appear in RTP: media + retransmission.
  CHECK_EQ(int(video.ssrcs.size()), 2);
  CHECK_EQ(video.ssrcs[0].id, 3596833830u);
  CHECK_EQ(video.ssrcs[0].cname, std::string("qGq14kA1laZOeu+V"));
  CHECK_EQ(video.ssrc_groups[0].semantics, std::string("FID"));
  CHECK_EQ(video.ssrc_groups[0].ssrcs[1], 4129790101u);
  CHECK(!video.extensions.empty());

  // Data channel: not RTP, so no codecs.
  CHECK_EQ(data.kind, std::string("application"));
  CHECK_EQ(data.protocol, std::string("UDP/DTLS/SCTP"));
  CHECK(data.codecs.empty());
  CHECK_EQ(data.formats[0], std::string("webrtc-datachannel"));
  CHECK_EQ(*data.attr("sctp-port"), std::string("5000"));
}

TEST(sdp_fingerprint_hash_name_any_case_and_several_lines) {
  // RFC 8122 §5: the hash name is case-insensitive, and several a=fingerprint
  // lines may be given. We keep the sha-256 one.
  std::string sha256 = "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99";
  std::string sha1 = "01:02:03:04:05:06:07:08:09:0A:0B:0C:0D:0E:0F:10:11:12:13:14";
  std::string base = "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                     "m=video 9 UDP/TLS/RTP/SAVPF 96\r\nc=IN IP4 0.0.0.0\r\na=mid:0\r\n"
                     "a=ice-ufrag:abcd\r\na=ice-pwd:abcdefghijklmnopqrstuvwx\r\na=setup:actpass\r\n"
                     "a=rtpmap:96 H264/90000\r\n";
  auto one = sdp::parse(base + "a=fingerprint:SHA-256 " + sha256 + "\r\n");
  CHECK(one.has_value());
  if (one) CHECK_EQ(one->media[0].fingerprint.algorithm, std::string("sha-256"));
  auto two = sdp::parse(base + "a=fingerprint:sha-256 " + sha256 + "\r\na=fingerprint:sha-1 " + sha1 + "\r\n");
  CHECK(two.has_value());
  if (two) {
    CHECK_EQ(two->media[0].fingerprint.algorithm, std::string("sha-256"));
    CHECK_EQ(two->media[0].fingerprint.digest.size(), size_t(32));
  }
}
