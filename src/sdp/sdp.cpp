#include "sdp/sdp.h"

#include <cctype>
#include <initializer_list>

namespace wr::sdp {

// ---------------------------------------------------------------------------
// Small text helpers (no exceptions: std::stoi is not an option)
// ---------------------------------------------------------------------------

static bool iequals(const std::string& a, const char* b) {
  size_t i = 0;
  for (; i < a.size() && b[i]; i++)
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  return i == a.size() && b[i] == '\0';
}

static std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) b++;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) e--;
  return s.substr(b, e - b);
}

// Split on a separator, dropping empty pieces: "a  b" -> {"a","b"}.
static std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t end = s.find(sep, pos);
    if (end == std::string::npos) end = s.size();
    if (end > pos) out.push_back(s.substr(pos, end - pos));
    pos = end + 1;
  }
  return out;
}

// "first rest of the line" -> first, rest. `rest` is empty if there is no space.
static void split_first(const std::string& s, std::string& first, std::string& rest) {
  size_t sp = s.find(' ');
  first = s.substr(0, sp);
  rest = sp == std::string::npos ? "" : trim(s.substr(sp + 1));
}

// Decimal digits only, bounded. Rejects "", "-1", "12abc" and overflow.
static bool parse_uint(const std::string& s, uint64_t max, uint64_t& out) {
  if (s.empty() || s.size() > 20) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    uint64_t digit = uint64_t(c - '0');
    if (v > (UINT64_MAX - digit) / 10) return false;
    v = v * 10 + digit;
  }
  if (v > max) return false;
  out = v;
  return true;
}

static bool fail(std::string& why, const char* message) {
  why = message;
  return false;
}

static int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// ---------------------------------------------------------------------------
// Struct helpers
// ---------------------------------------------------------------------------

const char* to_string(Direction d) {
  switch (d) {
    case Direction::SendRecv: return "sendrecv";
    case Direction::SendOnly: return "sendonly";
    case Direction::RecvOnly: return "recvonly";
    case Direction::Inactive: return "inactive";
  }
  return "?";
}

const char* to_string(Setup s) {
  switch (s) {
    case Setup::Unset: return "unset";
    case Setup::ActPass: return "actpass";
    case Setup::Active: return "active";
    case Setup::Passive: return "passive";
  }
  return "?";
}

bool Codec::is(const char* codec_name) const { return iequals(name, codec_name); }

std::string Codec::fmtp_param(const std::string& key) const {
  // "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f"
  for (const std::string& piece : split(fmtp, ';')) {
    std::string p = trim(piece);
    size_t eq = p.find('=');
    if (eq != std::string::npos && p.substr(0, eq) == key) return p.substr(eq + 1);
  }
  return "";
}

const Codec* Media::codec(int payload_type) const {
  for (const Codec& c : codecs)
    if (c.payload_type == payload_type) return &c;
  return nullptr;
}

const std::string* Media::attr(const std::string& name) const {
  for (const Attribute& a : attributes)
    if (a.name == name) return &a.value;
  return nullptr;
}

const Media* Session::by_mid(const std::string& mid) const {
  for (const Media& m : media)
    if (m.mid == mid) return &m;
  return nullptr;
}

// ---------------------------------------------------------------------------
// Attribute decoders. Each returns false if the value is malformed.
// ---------------------------------------------------------------------------

// "sha-256 0F:EB:E5:..." -> algorithm + bytes
static bool parse_fingerprint(const std::string& value, Fingerprint& out) {
  std::string algo, hex;
  split_first(value, algo, hex);
  if (algo.empty() || hex.empty()) return false;
  Bytes digest;
  // Exactly: two hex digits, then ':' between bytes.
  for (size_t i = 0; i < hex.size(); i += 3) {
    if (i + 1 >= hex.size()) return false;
    int hi = hex_digit(hex[i]), lo = hex_digit(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    if (i + 2 < hex.size() && hex[i + 2] != ':') return false;
    if (i + 2 == hex.size() - 1) return false;  // trailing ':'
    digest.push_back(uint8_t(hi << 4 | lo));
  }
  if (digest.size() < 20 || digest.size() > 64) return false;        // sha-1 .. sha-512
  if (iequals(algo, "sha-256") && digest.size() != 32) return false;  // the one WebRTC uses
  // Hash names are case-insensitive (RFC 8122 §5): store them in lower case,
  // so every user can compare with "sha-256".
  for (char& c : algo) c = char(std::tolower(static_cast<unsigned char>(c)));
  out.algorithm = algo;
  out.digest = digest;
  return true;
}

// RFC 8122 §5 allows several a=fingerprint lines (one per hash function). We
// can check sha-256, so keep that one if it is there; otherwise the first.
static bool add_fingerprint(const std::string& value, Fingerprint& out) {
  Fingerprint f;
  if (!parse_fingerprint(value, f)) return false;
  if (!out.present() || (out.algorithm != "sha-256" && f.algorithm == "sha-256")) out = f;
  return true;
}

static bool parse_setup(const std::string& value, Setup& out) {
  if (value == "actpass") out = Setup::ActPass;
  else if (value == "active") out = Setup::Active;
  else if (value == "passive") out = Setup::Passive;
  else return false;
  return true;
}

// RFC 8839 §5.4: ufrag is 4..256 characters, pwd is 22..256.
static bool valid_ice_text(const std::string& s, size_t min_len) { return s.size() >= min_len && s.size() <= 256; }

// Codecs known without an a=rtpmap line (RFC 3551 static payload types).
static void fill_static_codec(Codec& c) {
  if (c.payload_type == 0) { c.name = "PCMU"; c.clock_rate = 8000; c.channels = 1; }
  if (c.payload_type == 8) { c.name = "PCMA"; c.clock_rate = 8000; c.channels = 1; }
}

static Codec* find_codec(Media& m, const std::string& pt_text) {
  uint64_t pt;
  if (!parse_uint(pt_text, 127, pt)) return nullptr;
  for (Codec& c : m.codecs)
    if (c.payload_type == int(pt)) return &c;
  return nullptr;
}

// One a= line inside a media section. Unknown attributes are simply kept in
// m.attributes; a KNOWN attribute with a broken value is an error.
static bool apply_media_attribute(Media& m, const Attribute& a, std::string& why) {
  const std::string& n = a.name;
  const std::string& v = a.value;
  std::string first, rest;
  uint64_t num;

  if (n == "mid") {
    if (v.empty() || v.size() > 32) return fail(why, "bad mid");
    m.mid = v;
  } else if (n == "sendrecv") m.direction = Direction::SendRecv;
  else if (n == "sendonly") m.direction = Direction::SendOnly;
  else if (n == "recvonly") m.direction = Direction::RecvOnly;
  else if (n == "inactive") m.direction = Direction::Inactive;
  else if (n == "ice-ufrag") {
    if (!valid_ice_text(v, 4)) return fail(why, "ice-ufrag must be 4..256 characters");
    m.ice_ufrag = v;
  } else if (n == "ice-pwd") {
    if (!valid_ice_text(v, 22)) return fail(why, "ice-pwd must be 22..256 characters");
    m.ice_pwd = v;
  } else if (n == "fingerprint") {
    if (!add_fingerprint(v, m.fingerprint)) return fail(why, "bad fingerprint");
  } else if (n == "setup") {
    if (!parse_setup(v, m.setup)) return fail(why, "bad setup role");
  } else if (n == "rtcp-mux") m.rtcp_mux = true;
  else if (n == "rtcp-rsize") m.rtcp_rsize = true;
  else if (n == "msid") m.msid = v;
  else if (n == "rtpmap") {
    // a=rtpmap:<payload type> <name>/<clock rate>[/<channels>]
    split_first(v, first, rest);
    std::vector<std::string> parts = split(rest, '/');
    if (parts.size() < 2 || parts.size() > 3) return fail(why, "bad rtpmap");
    Codec* c = find_codec(m, first);
    if (!c) return true;  // describes a payload type the m= line does not list: ignore
    c->name = parts[0];
    if (!parse_uint(parts[1], 1000000, num) || num == 0) return fail(why, "bad rtpmap clock rate");
    c->clock_rate = uint32_t(num);
    c->channels = 0;
    if (parts.size() == 3) {
      if (!parse_uint(parts[2], 255, num)) return fail(why, "bad rtpmap channels");
      c->channels = int(num);
    }
  } else if (n == "fmtp") {
    // a=fmtp:<payload type> <codec-specific parameters>
    split_first(v, first, rest);
    if (Codec* c = find_codec(m, first)) c->fmtp = rest;
  } else if (n == "rtcp-fb") {
    // a=rtcp-fb:<payload type | *> <feedback type>
    split_first(v, first, rest);
    if (rest.empty()) return fail(why, "bad rtcp-fb");
    if (first == "*") {
      for (Codec& c : m.codecs) c.rtcp_fb.push_back(rest);
    } else if (Codec* c = find_codec(m, first)) {
      c->rtcp_fb.push_back(rest);
    }
  } else if (n == "extmap") {
    // a=extmap:<id>[/<direction>] <uri>
    split_first(v, first, rest);
    std::string id_text = first.substr(0, first.find('/'));
    std::string uri, extra;
    split_first(rest, uri, extra);
    if (!parse_uint(id_text, 255, num) || num == 0 || uri.empty()) return fail(why, "bad extmap");
    m.extensions.push_back({int(num), uri});
  } else if (n == "ssrc") {
    // a=ssrc:<id> <attribute>:<value>   — several lines per SSRC
    split_first(v, first, rest);
    if (!parse_uint(first, UINT32_MAX, num)) return fail(why, "bad ssrc");
    Ssrc* s = nullptr;
    for (Ssrc& existing : m.ssrcs)
      if (existing.id == uint32_t(num)) s = &existing;
    if (!s) {
      m.ssrcs.push_back({uint32_t(num), ""});
      s = &m.ssrcs.back();
    }
    if (rest.compare(0, 6, "cname:") == 0) s->cname = rest.substr(6);
  } else if (n == "ssrc-group") {
    // a=ssrc-group:<semantics> <ssrc> <ssrc> ...
    std::vector<std::string> parts = split(v, ' ');
    if (parts.size() < 2) return fail(why, "bad ssrc-group");
    SsrcGroup g;
    g.semantics = parts[0];
    for (size_t i = 1; i < parts.size(); i++) {
      if (!parse_uint(parts[i], UINT32_MAX, num)) return fail(why, "bad ssrc-group");
      g.ssrcs.push_back(uint32_t(num));
    }
    m.ssrc_groups.push_back(g);
  } else if (n == "rid") {
    // a=rid:<id> <send|recv> [<restrictions>]
    split_first(v, first, rest);
    std::string dir, params;
    split_first(rest, dir, params);
    if (first.empty() || (dir != "send" && dir != "recv")) return fail(why, "bad rid");
    m.rids.push_back({first, dir == "send", params});
  }
  return true;
}

// ---------------------------------------------------------------------------
// parse()
// ---------------------------------------------------------------------------

static bool parse_into(const std::string& text, Session& s, std::string& why, size_t& line_no) {
  if (text.size() > kMaxBytes) return fail(why, "SDP too large");

  // Session-level values that media sections inherit when they have none.
  std::string session_ufrag, session_pwd;
  Fingerprint session_fingerprint;
  Setup session_setup = Setup::Unset;

  bool seen_version = false, seen_origin = false;
  size_t pos = 0;
  while (pos < text.size()) {
    // ---- cut one line; accept CRLF (the standard) and bare LF --------------
    size_t eol = text.find('\n', pos);
    if (eol == std::string::npos) eol = text.size();
    std::string line = text.substr(pos, eol - pos);
    pos = eol + 1;
    line_no++;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;

    // ---- every line is "<letter>=<value>" ------------------------------------
    if (line.size() < 2 || line[1] != '=') return fail(why, "not a <type>=<value> line");
    char type = line[0];
    std::string value = line.substr(2);

    if (!seen_version) {
      if (type != 'v' || value != "0") return fail(why, "SDP must start with v=0");
      seen_version = true;
      continue;
    }

    switch (type) {
      case 'o': {
        std::vector<std::string> f = split(value, ' ');
        if (f.size() != 6) return fail(why, "o= needs 6 fields");
        s.origin = {f[0], f[1], f[2], f[5]};
        seen_origin = true;
        break;
      }
      case 's':
        s.name = value;
        break;
      case 'm': {
        // m=<kind> <port> <protocol> <format> <format> ...
        if (s.media.size() >= kMaxMediaSections) return fail(why, "too many media sections");
        std::vector<std::string> f = split(value, ' ');
        if (f.size() < 4) return fail(why, "m= needs kind, port, protocol, formats");
        Media m;
        m.kind = f[0];
        uint64_t port;
        if (!parse_uint(f[1].substr(0, f[1].find('/')), 65535, port)) return fail(why, "bad port in m= line");
        m.port = uint16_t(port);
        m.protocol = f[2];
        m.formats.assign(f.begin() + 3, f.end());
        // For RTP media every format is a payload type (0..127).
        if (m.protocol.find("RTP/") != std::string::npos) {
          for (const std::string& fmt : m.formats) {
            uint64_t pt;
            if (!parse_uint(fmt, 127, pt)) return fail(why, "payload type must be 0..127");
            Codec c;
            c.payload_type = int(pt);
            fill_static_codec(c);
            m.codecs.push_back(c);
          }
        }
        s.media.push_back(m);
        break;
      }
      case 'a': {
        // a=<name>  or  a=<name>:<value>
        Attribute a;
        size_t colon = value.find(':');
        a.name = value.substr(0, colon);
        if (colon != std::string::npos) a.value = trim(value.substr(colon + 1));
        if (a.name.empty()) return fail(why, "attribute without a name");

        if (!s.media.empty()) {  // inside a media section
          Media& m = s.media.back();
          if (!apply_media_attribute(m, a, why)) return false;
          m.attributes.push_back(a);
        } else {  // session level
          if (a.name == "group") {
            std::vector<std::string> parts = split(a.value, ' ');
            if (!parts.empty() && parts[0] == "BUNDLE") s.bundle.assign(parts.begin() + 1, parts.end());
          } else if (a.name == "ice-lite") {
            s.ice_lite = true;
          } else if (a.name == "ice-ufrag") {
            if (!valid_ice_text(a.value, 4)) return fail(why, "ice-ufrag must be 4..256 characters");
            session_ufrag = a.value;
          } else if (a.name == "ice-pwd") {
            if (!valid_ice_text(a.value, 22)) return fail(why, "ice-pwd must be 22..256 characters");
            session_pwd = a.value;
          } else if (a.name == "fingerprint") {
            if (!add_fingerprint(a.value, session_fingerprint)) return fail(why, "bad fingerprint");
          } else if (a.name == "setup") {
            if (!parse_setup(a.value, session_setup)) return fail(why, "bad setup role");
          }
          s.attributes.push_back(a);
        }
        break;
      }
      default:
        break;  // t=, c=, b=, ... : nothing WebRTC needs
    }
  }

  line_no = 0;  // errors below are about the whole document
  if (!seen_version) return fail(why, "empty SDP");
  if (!seen_origin) return fail(why, "missing o= line");

  for (Media& m : s.media) {
    if (m.ice_ufrag.empty()) m.ice_ufrag = session_ufrag;
    if (m.ice_pwd.empty()) m.ice_pwd = session_pwd;
    if (!m.fingerprint.present()) m.fingerprint = session_fingerprint;
    if (m.setup == Setup::Unset) m.setup = session_setup;
  }
  return true;
}

std::optional<Session> parse(const std::string& text, std::string* error) {
  Session s;
  std::string why;
  size_t line_no = 0;
  if (parse_into(text, s, why, line_no)) return s;
  if (error) *error = line_no ? "line " + std::to_string(line_no) + ": " + why : why;
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// serialize()
// ---------------------------------------------------------------------------

static bool one_of(const std::string& name, std::initializer_list<const char*> names) {
  for (const char* n : names)
    if (name == n) return true;
  return false;
}

// Attributes that serialize() writes from the decoded fields.
static bool is_decoded_media_attribute(const std::string& n) {
  return one_of(n, {"mid", "sendrecv", "sendonly", "recvonly", "inactive", "ice-ufrag", "ice-pwd", "fingerprint",
                    "setup", "rtcp-mux", "rtcp-rsize", "msid", "rtpmap", "fmtp", "rtcp-fb", "extmap", "ssrc",
                    "ssrc-group", "rid"});
}

static void line(std::string& out, const std::string& text) { out += text + "\r\n"; }

static void attribute_line(std::string& out, const Attribute& a) {
  line(out, a.value.empty() ? "a=" + a.name : "a=" + a.name + ":" + a.value);
}

static std::string fingerprint_text(const Fingerprint& f) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out = f.algorithm + " ";
  for (size_t i = 0; i < f.digest.size(); i++) {
    if (i) out += ':';
    out += kHex[f.digest[i] >> 4];
    out += kHex[f.digest[i] & 0xF];
  }
  return out;
}

static void serialize_media(std::string& out, const Media& m) {
  // m=<kind> <port> <protocol> <formats>. For RTP the formats ARE the payload
  // types of the codec list, in order of preference.
  std::string mline = "m=" + m.kind + " " + std::to_string(m.port) + " " + m.protocol;
  if (!m.codecs.empty()) {
    for (const Codec& c : m.codecs) mline += " " + std::to_string(c.payload_type);
  } else {
    for (const std::string& f : m.formats) mline += " " + f;
  }
  line(out, mline);
  line(out, "c=IN IP4 0.0.0.0");  // dummy: the real addresses are ICE candidates

  if (!m.ice_ufrag.empty()) line(out, "a=ice-ufrag:" + m.ice_ufrag);
  if (!m.ice_pwd.empty()) line(out, "a=ice-pwd:" + m.ice_pwd);
  if (m.fingerprint.present()) line(out, "a=fingerprint:" + fingerprint_text(m.fingerprint));
  if (m.setup != Setup::Unset) line(out, std::string("a=setup:") + to_string(m.setup));
  if (!m.mid.empty()) line(out, "a=mid:" + m.mid);
  for (const Extension& e : m.extensions) line(out, "a=extmap:" + std::to_string(e.id) + " " + e.uri);

  // Direction only applies to RTP media that is not rejected.
  if (!m.codecs.empty() && !m.rejected()) line(out, std::string("a=") + to_string(m.direction));
  if (!m.msid.empty()) line(out, "a=msid:" + m.msid);
  if (m.rtcp_mux) line(out, "a=rtcp-mux");
  if (m.rtcp_rsize) line(out, "a=rtcp-rsize");

  for (const Codec& c : m.codecs) {
    std::string pt = std::to_string(c.payload_type);
    if (!c.name.empty()) {
      std::string map = "a=rtpmap:" + pt + " " + c.name + "/" + std::to_string(c.clock_rate);
      if (c.channels) map += "/" + std::to_string(c.channels);
      line(out, map);
    }
    for (const std::string& fb : c.rtcp_fb) line(out, "a=rtcp-fb:" + pt + " " + fb);
    if (!c.fmtp.empty()) line(out, "a=fmtp:" + pt + " " + c.fmtp);
  }

  for (const Rid& r : m.rids)
    line(out, "a=rid:" + r.id + (r.send ? " send" : " recv") + (r.params.empty() ? "" : " " + r.params));
  for (const SsrcGroup& g : m.ssrc_groups) {
    std::string text = "a=ssrc-group:" + g.semantics;
    for (uint32_t id : g.ssrcs) text += " " + std::to_string(id);
    line(out, text);
  }
  for (const Ssrc& s : m.ssrcs)
    if (!s.cname.empty()) line(out, "a=ssrc:" + std::to_string(s.id) + " cname:" + s.cname);

  for (const Attribute& a : m.attributes)
    if (!is_decoded_media_attribute(a.name)) attribute_line(out, a);
}

std::string serialize(const Session& s) {
  std::string out;
  line(out, "v=0");
  line(out, "o=" + (s.origin.username.empty() ? "-" : s.origin.username) + " " +
                (s.origin.session_id.empty() ? "0" : s.origin.session_id) + " " +
                (s.origin.session_version.empty() ? "0" : s.origin.session_version) + " IN IP4 " +
                (s.origin.address.empty() ? "0.0.0.0" : s.origin.address));
  line(out, "s=" + (s.name.empty() ? "-" : s.name));
  line(out, "t=0 0");

  if (!s.bundle.empty()) {
    std::string group = "a=group:BUNDLE";
    for (const std::string& mid : s.bundle) group += " " + mid;
    line(out, group);
  }
  if (s.ice_lite) line(out, "a=ice-lite");
  for (const Attribute& a : s.attributes) {
    // Session-level credentials were copied into every media section by parse().
    if (one_of(a.name, {"ice-lite", "ice-ufrag", "ice-pwd", "fingerprint", "setup"})) continue;
    if (a.name == "group" && a.value.compare(0, 6, "BUNDLE") == 0) continue;
    attribute_line(out, a);
  }

  for (const Media& m : s.media) serialize_media(out, m);
  return out;
}

}  // namespace wr::sdp
