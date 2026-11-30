// sdp.h — Session Description Protocol parser (RFC 8866), Step 13.
//
// SDP is the text inside an "offer" or "answer". It is not a protocol that
// runs — it is a DESCRIPTION: "these are the media streams I propose, the
// codecs I understand, and the keys you need to reach and trust me".
//
// Every line is  <one letter>=<value>  and ends with CRLF. The order matters:
// lines before the first "m=" describe the whole session; each "m=" line
// starts a MEDIA SECTION, and the lines after it belong to that section.
//
//   v=0                                        version, always 0
//   o=- 7569803615920685066 2 IN IP4 127.0.0.1 origin: session id + version (version++ on renegotiation)
//   s=-                                        session name (unused)
//   t=0 0                                      time (unused)
//   a=group:BUNDLE 0 1                         these mids share ONE transport (one ICE + one DTLS)
//   ─────────────────────────────────────────  first media section
//   m=video 9 UDP/TLS/RTP/SAVPF 96 97 102      kind, port, protocol, payload types in order of preference
//   c=IN IP4 0.0.0.0                           address: a dummy — the real ones come from ICE candidates
//   a=ice-ufrag:ulhU                           ICE username fragment   (Step 7: goes into USERNAME)
//   a=ice-pwd:BU6qSvTq8r5urJB7FMI1aR53         ICE password            (Step 7: the HMAC key)
//   a=fingerprint:sha-256 0F:EB:...            hash of the DTLS certificate — binds the media keys to this SDP
//   a=setup:actpass                            who starts the DTLS handshake (active = client)
//   a=mid:1                                    name of this media section
//   a=sendonly                                 direction, from the point of view of whoever wrote this SDP
//   a=rtcp-mux                                 RTP and RTCP share one port
//   a=rtpmap:102 H264/90000                    payload type 102 means H.264, 90 kHz clock
//   a=fmtp:102 packetization-mode=1;profile-level-id=42e01f     codec parameters
//   a=rtcp-fb:102 nack pli                     feedback the sender accepts (here: "send me a keyframe")
//   a=rtpmap:103 rtx/90000                     103 = retransmissions ...
//   a=fmtp:103 apt=102                         ... of payload type 102
//   a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid     RTP header extension number 4 carries the mid
//   a=ssrc:3596833830 cname:qGq14kA1laZOeu+V   the stream id that will appear in every RTP packet
//
// "port 9" is the discard port: a placeholder that means "ask ICE". Port 0
// means the media section is REJECTED.
//
// What the parser gives you: the Session / Media structs below, with the
// attributes WebRTC needs already decoded, plus every "a=" line as written
// (attributes) so nothing is lost. All input is untrusted: sizes and numbers
// are bounded, and a malformed line that matters is an error, not a guess.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::sdp {

// "a=name:value", or a flag "a=name" (value empty).
struct Attribute {
  std::string name;
  std::string value;
};

// Always from the point of view of the side that WROTE the SDP.
enum class Direction { SendRecv, SendOnly, RecvOnly, Inactive };

// DTLS role (RFC 4145 / RFC 8842). An offer says actpass ("you choose");
// the answer picks active (I send the ClientHello) or passive (I wait).
enum class Setup { Unset, ActPass, Active, Passive };

const char* to_string(Direction d);
const char* to_string(Setup s);

// a=fingerprint:sha-256 0F:EB:E5:...   (RFC 8122)
struct Fingerprint {
  std::string algorithm;  // "sha-256"
  Bytes digest;           // 32 bytes for sha-256
  bool present() const { return !digest.empty(); }
};

// One payload type of a media section: a=rtpmap + a=fmtp + a=rtcp-fb.
struct Codec {
  int payload_type = -1;             // 0..127, the number carried in each RTP packet
  std::string name;                  // "H264", "opus", "rtx", ... (compare without case)
  uint32_t clock_rate = 0;           // RTP timestamp units per second: 90000 for video
  int channels = 0;                  // audio only ("opus/48000/2")
  std::string fmtp;                  // raw parameters: "packetization-mode=1;profile-level-id=42e01f"
  std::vector<std::string> rtcp_fb;  // "nack", "nack pli", "transport-cc", ...

  bool is(const char* codec_name) const;                  // case-insensitive
  std::string fmtp_param(const std::string& key) const;   // "" if absent
};

struct Extension {  // a=extmap:<id> <uri>
  int id = 0;
  std::string uri;
};

struct Ssrc {  // a=ssrc:<id> cname:<name>
  uint32_t id = 0;
  std::string cname;
};

struct SsrcGroup {  // a=ssrc-group:FID <media ssrc> <retransmission ssrc>
  std::string semantics;
  std::vector<uint32_t> ssrcs;
};

struct Rid {  // a=rid:<id> <send|recv> [restrictions]   (RFC 8851)
  std::string id;
  bool send = true;
  std::string params;  // "max-width=1920;max-height=1080;max-fps=30"
};

// One "m=" line and everything below it.
struct Media {
  std::string kind;                  // "audio", "video", "application"
  uint16_t port = 0;                 // 9 = placeholder (use ICE); 0 = rejected
  std::string protocol;              // "UDP/TLS/RTP/SAVPF" or "UDP/DTLS/SCTP"
  std::vector<std::string> formats;  // as written: "96", "97", ... or "webrtc-datachannel"

  std::string mid;
  Direction direction = Direction::SendRecv;  // the default when no direction line is present
  std::string ice_ufrag;
  std::string ice_pwd;
  Fingerprint fingerprint;
  Setup setup = Setup::Unset;
  bool rtcp_mux = false;
  bool rtcp_rsize = false;
  std::string msid;                  // "<stream id> <track id>"

  std::vector<Codec> codecs;         // in the m-line's order = order of preference
  std::vector<Extension> extensions;
  std::vector<Ssrc> ssrcs;
  std::vector<SsrcGroup> ssrc_groups;
  std::vector<Rid> rids;

  std::vector<Attribute> attributes;  // every a= line of this section, in order

  bool rejected() const { return port == 0; }
  const Codec* codec(int payload_type) const;
  const std::string* attr(const std::string& name) const;  // first match, or nullptr
};

struct Origin {  // o=<username> <session id> <session version> IN IP4 <address>
  std::string username;
  std::string session_id;
  std::string session_version;
  std::string address;
};

struct Session {
  Origin origin;
  std::string name;
  std::vector<std::string> bundle;  // the mids listed in a=group:BUNDLE
  bool ice_lite = false;
  std::vector<Attribute> attributes;  // session-level a= lines
  std::vector<Media> media;

  const Media* by_mid(const std::string& mid) const;
};

// Limits for untrusted input.
constexpr size_t kMaxBytes = 64 * 1024;
constexpr size_t kMaxMediaSections = 16;

// Parse a whole SDP. On failure returns nullopt and, if `error` is given,
// says which line was wrong and why.
//
// ICE credentials, fingerprint and setup may be written once at session level
// instead of in every media section; the parser copies them down, so callers
// only ever look at Media.
std::optional<Session> parse(const std::string& text, std::string* error = nullptr);

// Write a Session as SDP text (Step 14), CRLF line endings.
//
// The decoded fields are the source of truth: m= line, ICE, DTLS, mid,
// direction, codecs, extensions, SSRCs, rids. Entries of `attributes` are
// written only if their name is NOT one of the decoded ones — that is how an
// attribute this parser does not know survives parse() -> serialize().
// The output is equivalent to the input, not byte-identical (order may differ).
std::string serialize(const Session& s);

}  // namespace wr::sdp
