// negotiate.h — building the ANSWER to an offer (RFC 3264, RFC 8829 §5.3), Step 14.
//
// An offer says "this is what I propose". The answer must have the SAME media
// sections in the SAME order, and for each one say either "accepted, and here
// is the subset we both support" or "rejected" (port 0).
//
//   offer  (Chrome, a viewer)                answer (us, a camera)
//   ─────────────────────────────────────    ─────────────────────────────────────
//   a=group:BUNDLE 0 1                       a=group:BUNDLE 1          only the accepted ones
//   m=audio 9 ... 111 63 9 0 8               m=audio 0 ... 111         port 0: no audio (yet)
//   a=mid:0                                  a=mid:0
//   m=video 9 ... 96 97 102 ... 108 109      m=video 9 ... 108         ONE codec chosen from the list,
//   a=mid:1                                  a=mid:1                   with the OFFER's payload type number
//   a=ice-ufrag:ulhU / a=ice-pwd:...         a=ice-ufrag:<ours> / a=ice-pwd:<ours>
//   a=fingerprint:sha-256 <theirs>           a=fingerprint:sha-256 <ours>
//   a=setup:actpass  ("you choose")          a=setup:active            we start the DTLS handshake
//   a=recvonly                               a=sendonly                the mirror image
//   a=rtcp-mux                               a=rtcp-mux
//   a=rtpmap:108 H264/90000                  a=rtpmap:108 H264/90000
//   a=rtcp-fb:108 nack pli (and more)        only the feedback types both sides list
//
// The rules, one by one:
//   payload types  the answer reuses the offer's numbers: the offerer wrote the map
//   codecs         the intersection; H.264 must match in profile and packetization-mode
//   direction      what we are able to do, limited by what the offer allows
//   setup          offer "actpass" -> we pick "active" (recommended for the answerer)
//   BUNDLE         one transport only: sections outside the offer's BUNDLE group are rejected
//   rejected       port 0, left out of the BUNDLE group

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "sdp/sdp.h"

namespace wr::sdp {

// What this peer can do for one stream. One capability answers one media
// section of its kind; a second video section needs a second capability.
struct MediaCapability {
  std::string kind;  // "video" or "audio"
  bool can_send = false;
  bool can_recv = false;
  std::vector<Codec> codecs;            // supported codecs, best first (name, clock rate, fmtp, rtcp_fb)
  std::vector<std::string> extensions;  // RTP header extension URIs we implement
  bool rtcp_rsize = false;

  // Identity of the stream we send (used when can_send).
  uint32_t ssrc = 0;
  std::string cname;
  std::string msid;  // "<stream id> <track id>"
  std::vector<Rid> rids;  // optional: restrictions of the stream we send (offers only)
};

// a=rid (RFC 8851) for the stream we send, e.g. id "hi", params
// "max-width=1920;max-height=1080;max-fps=30". Matter uses rid to tell the
// viewer which allocated stream this media section carries.

// Everything of OURS that goes into a description.
struct LocalParams {
  std::string ice_ufrag;
  std::string ice_pwd;
  Fingerprint fingerprint;  // of our DTLS certificate
  std::vector<MediaCapability> media;
};

// The H.264 profile named by a profile-level-id (RFC 6184 §8.1, Table 5).
enum class H264Profile { ConstrainedBaseline, Baseline, Main, High, Other };
H264Profile h264_profile(const std::string& profile_level_id);

// Could `ours` be used for a payload type the peer offered as `offered`?
bool codecs_match(const Codec& offered, const Codec& ours);

// Build an OFFER (RFC 8829 §5.2): one media section per capability, all in
// one BUNDLE group, setup "actpass" (the answerer chooses the DTLS role),
// payload types numbered from 96 in our order of preference.
Session create_offer(const LocalParams& local);

// Check the answer we received against the offer we sent: same sections in
// the same order, chosen codecs among the ones we offered, a definite DTLS
// role, ICE credentials present. `notes` gets one line per section.
bool check_answer(const Session& offer, const Session& answer, std::string* error = nullptr,
                  std::vector<std::string>* notes = nullptr);

// Build the answer. Returns nullopt (and `error`) only if the offer cannot be
// answered at all, e.g. it has no ICE credentials. A media section we cannot
// serve is not an error: it is answered as rejected. `notes`, if given,
// receives one line per media section saying what was decided and why.
std::optional<Session> create_answer(const Session& offer, const LocalParams& local, std::string* error = nullptr,
                                     std::vector<std::string>* notes = nullptr);

}  // namespace wr::sdp
