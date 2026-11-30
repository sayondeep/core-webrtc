// SDP writer and answer tests, against the real Chrome offer in tests/data.

#include <string>

#include "ice/credentials.h"
#include "sdp/negotiate.h"
#include "sdp/sdp.h"
#include "test.h"
#include "test_data.h"

using namespace wr;

static sdp::Codec h264(const char* fmtp) {
  sdp::Codec c;
  c.payload_type = 96;
  c.name = "H264";
  c.clock_rate = 90000;
  c.fmtp = fmtp;
  return c;
}

// A camera: sends one H.264 video stream.
static sdp::LocalParams camera() {
  sdp::LocalParams local;
  local.ice_ufrag = "OURS";
  local.ice_pwd = "ourpasswordourpassword12";
  local.fingerprint.algorithm = "sha-256";
  local.fingerprint.digest = Bytes(32, 0xAB);
  sdp::MediaCapability video;
  video.kind = "video";
  video.can_send = true;
  video.codecs.push_back(h264("level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f"));
  video.codecs[0].rtcp_fb = {"nack", "nack pli", "made-up-feedback"};
  video.extensions = {"urn:ietf:params:rtp-hdrext:sdes:mid"};
  video.ssrc = 0x11223344;
  video.cname = "camera-cname";
  video.msid = "stream track";
  local.media.push_back(video);
  return local;
}

// ---- serialize ------------------------------------------------------------------

TEST(sdp_serialize_then_parse_gives_the_same_structs) {
  auto first = sdp::parse(test_data("chrome_offer.sdp"));
  CHECK(first.has_value());
  if (!first) return;
  std::string text = sdp::serialize(*first);
  std::string err;
  auto second = sdp::parse(text, &err);
  CHECK(second.has_value());
  if (!second) return;

  CHECK(second->bundle == first->bundle);
  CHECK_EQ(second->origin.session_id, first->origin.session_id);
  CHECK_EQ(second->media.size(), first->media.size());
  for (size_t i = 0; i < first->media.size(); i++) {
    const sdp::Media& a = first->media[i];
    const sdp::Media& b = second->media[i];
    CHECK_EQ(b.kind, a.kind);
    CHECK_EQ(b.protocol, a.protocol);
    CHECK(b.formats == a.formats);
    CHECK_EQ(b.mid, a.mid);
    CHECK(b.direction == a.direction);
    CHECK_EQ(b.ice_ufrag, a.ice_ufrag);
    CHECK_EQ(b.ice_pwd, a.ice_pwd);
    CHECK(b.fingerprint.digest == a.fingerprint.digest);
    CHECK(b.setup == a.setup);
    CHECK(b.rtcp_mux == a.rtcp_mux);
    CHECK_EQ(b.msid, a.msid);
    CHECK_EQ(b.codecs.size(), a.codecs.size());
    for (size_t c = 0; c < a.codecs.size() && c < b.codecs.size(); c++) {
      CHECK_EQ(b.codecs[c].payload_type, a.codecs[c].payload_type);
      CHECK_EQ(b.codecs[c].name, a.codecs[c].name);
      CHECK_EQ(b.codecs[c].fmtp, a.codecs[c].fmtp);
      CHECK(b.codecs[c].rtcp_fb == a.codecs[c].rtcp_fb);
    }
    CHECK_EQ(b.extensions.size(), a.extensions.size());
    CHECK_EQ(b.ssrcs.size(), a.ssrcs.size());
    CHECK_EQ(b.ssrc_groups.size(), a.ssrc_groups.size());
  }
  // An attribute the parser does not decode survived the round trip.
  CHECK_EQ(*second->media[2].attr("sctp-port"), std::string("5000"));
  CHECK(text.find("a=fingerprint:sha-256 0F:EB:E5:BA") != std::string::npos);
}

// ---- codec matching ---------------------------------------------------------------

TEST(h264_profile_from_profile_level_id) {
  CHECK(sdp::h264_profile("42e01f") == sdp::H264Profile::ConstrainedBaseline);
  CHECK(sdp::h264_profile("42001f") == sdp::H264Profile::Baseline);
  CHECK(sdp::h264_profile("4d001f") == sdp::H264Profile::Main);
  CHECK(sdp::h264_profile("64001f") == sdp::H264Profile::High);
  CHECK(sdp::h264_profile("") == sdp::H264Profile::Baseline);  // the default
  CHECK(sdp::h264_profile("zzzzzz") == sdp::H264Profile::Other);
  CHECK(sdp::h264_profile("42e0") == sdp::H264Profile::Other);
}

TEST(h264_must_match_in_profile_and_packetization_mode) {
  sdp::Codec ours = h264("packetization-mode=1;profile-level-id=42e01f");
  CHECK(sdp::codecs_match(h264("level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f"), ours));
  CHECK(sdp::codecs_match(h264("packetization-mode=1;profile-level-id=42e028"), ours));   // other LEVEL is fine
  CHECK(!sdp::codecs_match(h264("packetization-mode=0;profile-level-id=42e01f"), ours));  // other mode
  CHECK(!sdp::codecs_match(h264("profile-level-id=42e01f"), ours));                       // mode absent = 0
  CHECK(!sdp::codecs_match(h264("packetization-mode=1;profile-level-id=64001f"), ours));  // High
  sdp::Codec vp8 = h264("");
  vp8.name = "VP8";
  CHECK(!sdp::codecs_match(vp8, ours));
}

// ---- create_answer ------------------------------------------------------------------

TEST(answer_to_a_real_chrome_offer) {
  auto offer = sdp::parse(test_data("chrome_offer.sdp"));  // audio recvonly, video sendonly, data channel
  CHECK(offer.has_value());
  if (!offer) return;

  // Chrome's video section is "sendonly"; make it a viewer's "recvonly" for this test.
  offer->media[1].direction = sdp::Direction::RecvOnly;

  std::string err;
  std::vector<std::string> notes;
  auto answer = sdp::create_answer(*offer, camera(), &err, &notes);
  CHECK(answer.has_value());
  if (!answer) return;
  CHECK_EQ(int(notes.size()), 3);

  // Same sections, same order, same mids.
  CHECK_EQ(int(answer->media.size()), 3);
  for (size_t i = 0; i < 3; i++) {
    CHECK_EQ(answer->media[i].kind, offer->media[i].kind);
    CHECK_EQ(answer->media[i].mid, offer->media[i].mid);
  }
  // Audio and data: rejected (port 0) and not in the BUNDLE group.
  CHECK(answer->media[0].rejected());
  CHECK(answer->media[2].rejected());
  CHECK_EQ(int(answer->bundle.size()), 1);
  CHECK_EQ(answer->bundle[0], std::string("1"));

  const sdp::Media& v = answer->media[1];
  CHECK(!v.rejected());
  CHECK(v.direction == sdp::Direction::SendOnly);  // mirror of recvonly
  CHECK_EQ(v.ice_ufrag, std::string("OURS"));       // OUR credentials, not Chrome's
  CHECK(v.fingerprint.digest == Bytes(32, 0xAB));
  CHECK(v.setup == sdp::Setup::Active);             // offer said actpass
  CHECK(v.rtcp_mux);

  // One codec, with Chrome's payload type number for Constrained Baseline, mode 1.
  CHECK_EQ(int(v.codecs.size()), 1);
  CHECK_EQ(v.codecs[0].payload_type, 108);
  CHECK(v.codecs[0].is("H264"));
  // Feedback: only what both sides list, in our order.
  CHECK_EQ(int(v.codecs[0].rtcp_fb.size()), 2);
  CHECK_EQ(v.codecs[0].rtcp_fb[0], std::string("nack"));
  CHECK_EQ(v.codecs[0].rtcp_fb[1], std::string("nack pli"));
  // The one extension we implement, with Chrome's id.
  CHECK_EQ(int(v.extensions.size()), 1);
  CHECK_EQ(v.extensions[0].uri, std::string("urn:ietf:params:rtp-hdrext:sdes:mid"));
  // Our stream is announced.
  CHECK_EQ(v.ssrcs[0].id, 0x11223344u);
  CHECK_EQ(v.msid, std::string("stream track"));

  // And the text we would send parses again.
  std::string text = sdp::serialize(*answer);
  auto again = sdp::parse(text, &err);
  CHECK(again.has_value());
  CHECK(text.find("m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n") != std::string::npos);
  CHECK(text.find("m=video 9 UDP/TLS/RTP/SAVPF 108\r\n") != std::string::npos);
  CHECK(text.find("a=group:BUNDLE 1\r\n") != std::string::npos);
}

TEST(answer_direction_follows_the_offer) {
  auto offer = sdp::parse(test_data("chrome_offer.sdp"));
  if (!offer) return;
  auto dir = [&](sdp::Direction offered, bool can_send, bool can_recv) {
    offer->media[1].direction = offered;
    sdp::LocalParams local = camera();
    local.media[0].can_send = can_send;
    local.media[0].can_recv = can_recv;
    return sdp::create_answer(*offer, local)->media[1].direction;
  };
  using D = sdp::Direction;
  CHECK(dir(D::RecvOnly, true, false) == D::SendOnly);
  CHECK(dir(D::SendRecv, true, false) == D::SendOnly);
  CHECK(dir(D::SendOnly, true, false) == D::Inactive);  // they only send, we only send
  CHECK(dir(D::SendRecv, true, true) == D::SendRecv);
  CHECK(dir(D::SendOnly, true, true) == D::RecvOnly);
  CHECK(dir(D::Inactive, true, true) == D::Inactive);
}

TEST(answer_rejects_what_it_cannot_serve) {
  auto offer = sdp::parse(test_data("chrome_offer.sdp"));
  if (!offer) return;
  offer->media[1].direction = sdp::Direction::RecvOnly;

  // No codec in common -> the video section is rejected, not an error.
  sdp::LocalParams local = camera();
  local.media[0].codecs[0].name = "H266";
  auto answer = sdp::create_answer(*offer, local);
  CHECK(answer.has_value());
  CHECK(answer->media[1].rejected());
  CHECK(answer->bundle.empty());

  // A section outside the BUNDLE group cannot share our single transport.
  offer->bundle = {"0", "2"};
  answer = sdp::create_answer(*offer, camera());
  CHECK(answer->media[1].rejected());

  // If the offerer insists on being the DTLS client, we take the other role.
  offer->bundle = {"0", "1", "2"};
  offer->media[1].setup = sdp::Setup::Active;
  CHECK(sdp::create_answer(*offer, camera())->media[1].setup == sdp::Setup::Passive);

  // An offer that could be accepted but lacks ICE credentials is an error.
  std::string err;
  offer->media[1].ice_pwd.clear();
  CHECK(!sdp::create_answer(*offer, camera(), &err).has_value());
  CHECK(err.find("ICE credentials") != std::string::npos);
}

TEST(ice_credentials_are_random_and_well_formed) {
  ice::Credentials a = ice::random_credentials(), b = ice::random_credentials();
  CHECK_EQ(int(a.ufrag.size()), 4);
  CHECK_EQ(int(a.pwd.size()), 24);
  CHECK(a.pwd != b.pwd);
  // They must survive our own SDP parser's rules (>= 4 and >= 22 characters).
  std::string text = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=ice-ufrag:" + a.ufrag +
                     "\r\na=ice-pwd:" + a.pwd + "\r\n";
  CHECK(sdp::parse(text).has_value());
}

// ---- create_offer / check_answer ------------------------------------------------------

TEST(offer_from_a_camera) {
  sdp::LocalParams local = camera();
  local.media[0].rids.push_back({"hi", true, "max-width=1920;max-height=1080;max-fps=30"});
  sdp::Session offer = sdp::create_offer(local);
  std::string text = sdp::serialize(offer);

  auto parsed = sdp::parse(text);  // our own parser accepts what our writer wrote
  CHECK(parsed.has_value());
  if (!parsed) return;
  CHECK_EQ(int(parsed->media.size()), 1);
  const sdp::Media& m = parsed->media[0];
  CHECK_EQ(m.mid, std::string("0"));
  CHECK(m.setup == sdp::Setup::ActPass);
  CHECK(m.direction == sdp::Direction::SendOnly);
  CHECK_EQ(m.codecs[0].payload_type, 96);
  CHECK_EQ(m.extensions[0].id, 1);
  CHECK_EQ(m.rids[0].id, std::string("hi"));
  CHECK_EQ(int(parsed->bundle.size()), 1);
  CHECK(text.find("a=rid:hi send max-width=1920;max-height=1080;max-fps=30\r\n") != std::string::npos);
}

TEST(check_answer_accepts_a_fitting_answer_and_rejects_others) {
  sdp::Session offer = sdp::create_offer(camera());

  // A viewer answering our offer: the same function we use when WE answer.
  sdp::LocalParams viewer;
  viewer.ice_ufrag = "VIEW";
  viewer.ice_pwd = "viewerpasswordviewerpass";
  viewer.fingerprint.algorithm = "sha-256";
  viewer.fingerprint.digest = Bytes(32, 0xCD);
  sdp::MediaCapability recv;
  recv.kind = "video";
  recv.can_recv = true;
  recv.codecs.push_back(h264("packetization-mode=1;profile-level-id=42e01f"));
  viewer.media.push_back(recv);

  auto answer = sdp::create_answer(offer, viewer);
  CHECK(answer.has_value());
  if (!answer) return;
  CHECK(answer->media[0].direction == sdp::Direction::RecvOnly);

  std::string err;
  CHECK(sdp::check_answer(offer, *answer, &err));

  sdp::Session bad = *answer;
  bad.media[0].setup = sdp::Setup::ActPass;  // must choose
  CHECK(!sdp::check_answer(offer, bad, &err));
  bad = *answer;
  bad.media[0].codecs[0].payload_type = 120;  // never offered
  CHECK(!sdp::check_answer(offer, bad, &err));
  bad = *answer;
  bad.media[0].mid = "7";
  CHECK(!sdp::check_answer(offer, bad, &err));
  bad = *answer;
  bad.media.push_back(bad.media[0]);
  CHECK(!sdp::check_answer(offer, bad, &err));
}
