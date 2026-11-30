#include "sdp/negotiate.h"

#include <cstdlib>

#include "platform/platform.h"

namespace wr::sdp {

H264Profile h264_profile(const std::string& plid) {
  // Absent means Baseline, level 1 (RFC 6184 §8.1).
  if (plid.empty()) return H264Profile::Baseline;
  if (plid.size() != 6) return H264Profile::Other;
  for (char c : plid)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return H264Profile::Other;
  unsigned long v = std::strtoul(plid.c_str(), nullptr, 16);
  unsigned profile_idc = (v >> 16) & 0xff;  // byte 1: which profile
  unsigned flags = (v >> 8) & 0xff;         // byte 2: constraint_set0..5 flags
  // The constraint flags can narrow a profile: Baseline + constraint_set1
  // ("also decodable as Main") is CONSTRAINED Baseline — what every browser offers.
  switch (profile_idc) {
    case 0x42: return (flags & 0x40) ? H264Profile::ConstrainedBaseline : H264Profile::Baseline;
    case 0x4D: return (flags & 0x80) ? H264Profile::ConstrainedBaseline : H264Profile::Main;
    case 0x64: return flags == 0 ? H264Profile::High : H264Profile::Other;
    default: return H264Profile::Other;
  }
}

bool codecs_match(const Codec& offered, const Codec& ours) {
  if (!offered.is(ours.name.c_str())) return false;
  if (offered.clock_rate != ours.clock_rate) return false;
  if ((offered.channels ? offered.channels : 1) != (ours.channels ? ours.channels : 1)) return false;

  if (ours.is("H264")) {
    // Two things in the fmtp must agree, or the receiver cannot decode:
    //  - packetization-mode: how NAL units are put into RTP packets (absent = 0)
    //  - the profile part of profile-level-id (the LEVEL may differ)
    std::string a = offered.fmtp_param("packetization-mode"), b = ours.fmtp_param("packetization-mode");
    if ((a.empty() ? "0" : a) != (b.empty() ? "0" : b)) return false;
    H264Profile pa = h264_profile(offered.fmtp_param("profile-level-id"));
    H264Profile pb = h264_profile(ours.fmtp_param("profile-level-id"));
    if (pa == H264Profile::Other || pa != pb) return false;
  }
  return true;
}

static bool contains(const std::vector<std::string>& list, const std::string& item) {
  for (const std::string& s : list)
    if (s == item) return true;
  return false;
}

// A random 63-bit decimal number for the o= line (RFC 8829 §5.2.1).
static std::string random_session_id() {
  uint8_t r[8];
  platform::fill_random(r, sizeof r);
  uint64_t v = 0;
  for (uint8_t b : r) v = v << 8 | b;
  return std::to_string(v >> 1);
}

Session create_offer(const LocalParams& local) {
  Session offer;
  offer.origin = {"-", random_session_id(), "1", "0.0.0.0"};
  offer.name = "-";
  offer.attributes.push_back({"ice-options", "trickle"});

  int next_pt = 96;  // 96..127 are the "dynamic" payload types: the SDP says what they mean
  for (size_t i = 0; i < local.media.size(); i++) {
    const MediaCapability& cap = local.media[i];
    Media m;
    m.kind = cap.kind;
    m.port = 9;
    m.protocol = "UDP/TLS/RTP/SAVPF";
    m.mid = std::to_string(i);
    m.ice_ufrag = local.ice_ufrag;
    m.ice_pwd = local.ice_pwd;
    m.fingerprint = local.fingerprint;
    m.setup = Setup::ActPass;  // "you choose" — RFC 8842 requires actpass in an offer
    m.rtcp_mux = true;
    m.rtcp_rsize = cap.rtcp_rsize;
    m.direction = cap.can_send && cap.can_recv ? Direction::SendRecv
                : cap.can_send ? Direction::SendOnly
                : cap.can_recv ? Direction::RecvOnly
                : Direction::Inactive;

    for (const Codec& ours : cap.codecs) {
      Codec c = ours;
      // Static payload types (PCMU 0, PCMA 8) keep their number; others get the next dynamic one.
      if (c.payload_type < 0 || c.payload_type >= 96) c.payload_type = next_pt++;
      m.codecs.push_back(c);
    }
    // Header extensions: we pick the ids (1..14 fit the one-byte header form).
    for (size_t e = 0; e < cap.extensions.size(); e++) m.extensions.push_back({int(e + 1), cap.extensions[e]});

    if (cap.can_send) {
      m.msid = cap.msid;
      m.ssrcs.push_back({cap.ssrc, cap.cname});
      m.rids = cap.rids;
    }
    offer.bundle.push_back(m.mid);
    offer.media.push_back(m);
  }
  return offer;
}

bool check_answer(const Session& offer, const Session& answer, std::string* error, std::vector<std::string>* notes) {
  auto fail = [&](const std::string& why) {
    if (error) *error = why;
    return false;
  };
  if (answer.media.size() != offer.media.size())
    return fail("answer has " + std::to_string(answer.media.size()) + " media sections, offer had " +
                std::to_string(offer.media.size()));

  for (size_t i = 0; i < offer.media.size(); i++) {
    const Media& om = offer.media[i];
    const Media& am = answer.media[i];
    std::string label = "m[" + std::to_string(i) + "] " + om.kind + " mid=" + om.mid + ": ";
    if (am.kind != om.kind || am.mid != om.mid) return fail(label + "answer section does not match (kind or mid)");

    if (am.rejected()) {
      if (notes) notes->push_back(label + "rejected by the peer");
      continue;
    }
    if (am.ice_ufrag.empty() || am.ice_pwd.empty()) return fail(label + "no ICE credentials in the answer");
    if (!am.fingerprint.present()) return fail(label + "no DTLS fingerprint in the answer");
    // We offered actpass, so the answer must choose.
    if (am.setup != Setup::Active && am.setup != Setup::Passive) return fail(label + "answer must say setup active or passive");
    if (am.codecs.empty()) return fail(label + "accepted but no codec");
    for (const Codec& c : am.codecs) {
      const Codec* offered = om.codec(c.payload_type);
      if (!offered) return fail(label + "answer uses payload type " + std::to_string(c.payload_type) + " we did not offer");
      if (!c.is(offered->name.c_str())) return fail(label + "payload type " + std::to_string(c.payload_type) + " changed codec");
    }
    if (notes) {
      const Codec& c = am.codecs[0];
      notes->push_back(label + "accepted - peer is " + to_string(am.direction) + ", " + c.name + " as payload type " +
                       std::to_string(c.payload_type) + ", peer's setup " + to_string(am.setup) +
                       (am.setup == Setup::Active ? " (it will start DTLS)" : " (we will start DTLS)"));
    }
  }
  return true;
}

std::optional<Session> create_answer(const Session& offer, const LocalParams& local, std::string* error,
                                     std::vector<std::string>* notes) {
  auto fail = [&](const std::string& why) {
    if (error) *error = why;
    return std::nullopt;
  };
  if (offer.media.empty()) return fail("the offer has no media sections");

  Session answer;
  answer.origin = {"-", random_session_id(), "1", "0.0.0.0"};
  answer.name = "-";
  answer.attributes.push_back({"ice-options", "trickle"});  // our candidates will follow one by one

  // We run ONE transport. The offer's BUNDLE group says which sections may
  // share it; without a group, only the first usable section gets it.
  bool transport_taken = false;
  std::vector<bool> capability_used(local.media.size(), false);

  for (size_t i = 0; i < offer.media.size(); i++) {
    const Media& om = offer.media[i];
    Media am;
    am.kind = om.kind;
    am.protocol = om.protocol;
    am.mid = om.mid;
    std::string label = "m[" + std::to_string(i) + "] " + om.kind + " mid=" + om.mid + ": ";

    // ---- can we serve this section at all? -----------------------------------
    std::string reject;
    const MediaCapability* cap = nullptr;
    size_t cap_index = 0;
    if (om.rejected()) {
      reject = "already rejected in the offer";
    } else if (offer.bundle.empty() ? transport_taken : !contains(offer.bundle, om.mid)) {
      reject = "not in the BUNDLE group (we run a single transport)";
    } else if (om.protocol != "UDP/TLS/RTP/SAVPF") {
      reject = om.kind == "application" ? "data channels are not supported yet" : "protocol " + om.protocol + " not supported";
    } else {
      for (size_t c = 0; c < local.media.size() && !cap; c++) {
        if (!capability_used[c] && local.media[c].kind == om.kind) {
          cap = &local.media[c];
          cap_index = c;
        }
      }
      if (!cap) reject = "we have no " + om.kind + " to offer";
    }

    // ---- an acceptable section must be complete --------------------------------
    if (reject.empty()) {
      if (om.ice_ufrag.empty() || om.ice_pwd.empty()) return fail(label + "no ICE credentials in the offer");
      if (!om.fingerprint.present()) return fail(label + "no DTLS fingerprint in the offer");
      if (om.setup == Setup::Unset) return fail(label + "no a=setup in the offer");
      if (!om.rtcp_mux) reject = "rtcp-mux is required";
    }

    // ---- codecs: ours, in our order, with the OFFER's payload type numbers -----
    if (reject.empty()) {
      for (const Codec& ours : cap->codecs) {
        for (const Codec& offered : om.codecs) {
          if (!codecs_match(offered, ours)) continue;
          Codec c = ours;
          c.payload_type = offered.payload_type;
          c.rtcp_fb.clear();
          for (const std::string& fb : ours.rtcp_fb)
            if (contains(offered.rtcp_fb, fb)) c.rtcp_fb.push_back(fb);  // feedback both sides list
          am.codecs.push_back(c);
          break;
        }
      }
      if (am.codecs.empty()) reject = "no codec in common";
    }

    if (!reject.empty()) {
      // Rejected: port 0. The m= line still needs one format to be valid SDP.
      am.port = 0;
      am.codecs.clear();
      am.formats.assign(om.formats.begin(), om.formats.begin() + (om.formats.empty() ? 0 : 1));
      if (notes) notes->push_back(label + "REJECTED - " + reject);
      answer.media.push_back(am);
      continue;
    }

    // ---- accepted ----------------------------------------------------------------
    capability_used[cap_index] = true;
    transport_taken = true;
    am.port = 9;
    am.ice_ufrag = local.ice_ufrag;
    am.ice_pwd = local.ice_pwd;
    am.fingerprint = local.fingerprint;
    // DTLS role: the offerer said "actpass" (either) -> we take active, i.e. we
    // send the ClientHello. If the offerer insisted on active, we wait.
    am.setup = om.setup == Setup::Active ? Setup::Passive : Setup::Active;
    am.rtcp_mux = true;
    am.rtcp_rsize = om.rtcp_rsize && cap->rtcp_rsize;

    // Direction: what we can do, limited by what the offerer is willing to do.
    bool they_send = om.direction == Direction::SendRecv || om.direction == Direction::SendOnly;
    bool they_recv = om.direction == Direction::SendRecv || om.direction == Direction::RecvOnly;
    bool we_send = cap->can_send && they_recv;
    bool we_recv = cap->can_recv && they_send;
    am.direction = we_send && we_recv ? Direction::SendRecv
                 : we_send ? Direction::SendOnly
                 : we_recv ? Direction::RecvOnly
                 : Direction::Inactive;

    // Header extensions: those we implement, with the offer's id numbers.
    for (const Extension& e : om.extensions)
      if (contains(cap->extensions, e.uri)) am.extensions.push_back(e);

    // Announce the stream we will send.
    if (we_send) {
      am.msid = cap->msid;
      am.ssrcs.push_back({cap->ssrc, cap->cname});
    }

    answer.bundle.push_back(am.mid);
    if (notes) {
      const Codec& c = am.codecs[0];
      notes->push_back(label + "accepted - " + to_string(am.direction) + ", " + c.name + " as payload type " +
                       std::to_string(c.payload_type) + ", setup " + to_string(am.setup));
    }
    answer.media.push_back(am);
  }
  return answer;
}

}  // namespace wr::sdp
