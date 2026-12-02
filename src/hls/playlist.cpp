// playlist.cpp — Step C1.6: read HLS playlists. See playlist.h.

#include "hls/playlist.h"

#include <cmath>
#include <cstdlib>

namespace wr::hls {

namespace {

bool fail(std::string* error, size_t line, const std::string& text) {
  if (error) *error = "line " + std::to_string(line) + ": " + text;
  return false;
}

// Lines end with \n or \r\n; spaces and tabs at the end are not part of a line.
std::vector<std::string_view> lines(std::string_view text) {
  std::vector<std::string_view> out;
  while (!text.empty()) {
    size_t end = text.find('\n');
    std::string_view line = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
    out.push_back(line);
  }
  return out;
}

// "#EXT-X-MAP:URI=..." -> name "EXT-X-MAP", value "URI=...". False for a URL or a comment.
bool tag(std::string_view line, std::string_view& name, std::string_view& value) {
  if (line.substr(0, 4) != "#EXT") return false;
  size_t colon = line.find(':');
  name = line.substr(1, colon == std::string_view::npos ? colon : colon - 1);
  value = colon == std::string_view::npos ? std::string_view() : line.substr(colon + 1);
  return true;
}

// Digits only: strtoull alone would also accept "-1", " 7" and "0x10".
bool integer(std::string_view s, uint64_t& out) {
  if (s.empty() || s.size() > 19) return false;
  out = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    out = out * 10 + uint64_t(c - '0');
  }
  return true;
}

// Digits with at most one '.', as EXTINF and FRAME-RATE write them.
bool decimal(std::string_view s, double& out) {
  if (s.empty() || s.size() > 30) return false;
  bool dot = false, digit = false;
  for (char c : s) {
    if (c == '.' && !dot) dot = true;
    else if (c >= '0' && c <= '9') digit = true;
    else return false;
  }
  if (!digit) return false;
  out = std::strtod(std::string(s).c_str(), nullptr);
  return true;
}

// "274201@719", or "274201": then it starts where the previous range of the same URL ended.
bool byte_range(std::string_view s, ByteRange& out, bool& has_offset) {
  size_t at = s.find('@');
  has_offset = at != std::string_view::npos;
  if (!integer(s.substr(0, at), out.length)) return false;
  return !has_offset || integer(s.substr(at + 1), out.offset);
}

}  // namespace

std::optional<Attributes> parse_attributes(std::string_view text) {
  Attributes out;
  size_t i = 0;
  while (i < text.size()) {
    size_t eq = text.find('=', i);
    if (eq == std::string_view::npos || eq == i) return std::nullopt;
    std::string name(text.substr(i, eq - i));
    i = eq + 1;
    std::string value;
    if (i < text.size() && text[i] == '"') {  // quoted: runs to the next quote, commas included
      size_t close = text.find('"', i + 1);
      if (close == std::string_view::npos) return std::nullopt;
      value = std::string(text.substr(i + 1, close - i - 1));
      i = close + 1;
      if (i < text.size() && text[i] != ',') return std::nullopt;
    } else {
      size_t comma = text.find(',', i);
      if (comma == std::string_view::npos) comma = text.size();
      value = std::string(text.substr(i, comma - i));
      i = comma;
    }
    out.emplace_back(std::move(name), std::move(value));
    if (i < text.size()) i++;  // the comma
  }
  return out;
}

const std::string* find(const Attributes& a, std::string_view name) {
  for (const auto& pair : a)
    if (pair.first == name) return &pair.second;
  return nullptr;
}

bool is_master(std::string_view text) {
  return text.find("#EXT-X-STREAM-INF") != std::string_view::npos;
}

// ----------------------------------------------------------------- master
std::optional<MasterPlaylist> parse_master(std::string_view text, std::string* error) {
  MasterPlaylist p;
  std::optional<Variant> pending;  // a STREAM-INF waiting for its URL line
  auto all = lines(text);
  if (all.empty() || all[0] != "#EXTM3U") return fail(error, 1, "a playlist starts with #EXTM3U"), std::nullopt;

  for (size_t n = 1; n < all.size(); n++) {
    std::string_view line = all[n], name, value;
    size_t number = n + 1;
    if (line.empty()) continue;
    if (!tag(line, name, value)) {
      if (line[0] == '#') continue;  // a comment
      if (!pending) return fail(error, number, "a URL without #EXT-X-STREAM-INF before it"), std::nullopt;
      pending->uri = std::string(line);
      p.variants.push_back(*pending);
      pending.reset();
      continue;
    }
    if (pending) return fail(error, number, "#EXT-X-STREAM-INF must be followed by its URL"), std::nullopt;

    if (name == "EXT-X-VERSION") {
      uint64_t v;
      if (!integer(value, v)) return fail(error, number, "bad version"), std::nullopt;
      p.version = int(v);
    } else if (name == "EXT-X-INDEPENDENT-SEGMENTS") {
      p.independent_segments = true;
    } else if (name == "EXT-X-STREAM-INF") {
      auto a = parse_attributes(value);
      if (!a) return fail(error, number, "malformed attribute list"), std::nullopt;
      Variant v;
      uint64_t u = 0;
      const std::string* s = find(*a, "BANDWIDTH");
      if (!s || !integer(*s, u)) return fail(error, number, "EXT-X-STREAM-INF needs BANDWIDTH"), std::nullopt;
      v.bandwidth = uint32_t(u);
      if ((s = find(*a, "AVERAGE-BANDWIDTH")) && integer(*s, u)) v.average_bandwidth = uint32_t(u);
      if ((s = find(*a, "CODECS"))) v.codecs = *s;
      if ((s = find(*a, "AUDIO"))) v.audio = *s;
      if ((s = find(*a, "FRAME-RATE")) && !decimal(*s, v.frame_rate)) return fail(error, number, "bad FRAME-RATE"), std::nullopt;
      if ((s = find(*a, "RESOLUTION"))) {
        size_t x = s->find('x');
        uint64_t w = 0, h = 0;
        if (x == std::string::npos || !integer(std::string_view(*s).substr(0, x), w) || !integer(std::string_view(*s).substr(x + 1), h))
          return fail(error, number, "RESOLUTION is <width>x<height>"), std::nullopt;
        v.width = uint32_t(w);
        v.height = uint32_t(h);
      }
      pending = v;
    } else if (name == "EXT-X-MEDIA") {
      auto a = parse_attributes(value);
      if (!a) return fail(error, number, "malformed attribute list"), std::nullopt;
      Rendition r;
      const std::string* s;
      if ((s = find(*a, "TYPE"))) r.type = *s;
      if ((s = find(*a, "GROUP-ID"))) r.group = *s;
      if ((s = find(*a, "NAME"))) r.name = *s;
      if ((s = find(*a, "LANGUAGE"))) r.language = *s;
      if ((s = find(*a, "URI"))) r.uri = *s;
      if ((s = find(*a, "DEFAULT"))) r.is_default = *s == "YES";
      if (r.type.empty() || r.group.empty()) return fail(error, number, "EXT-X-MEDIA needs TYPE and GROUP-ID"), std::nullopt;
      p.renditions.push_back(r);
    } else if (name == "EXTINF" || name == "EXT-X-TARGETDURATION") {
      return fail(error, number, "a media playlist tag in a master playlist"), std::nullopt;
    }
    // any other tag: unknown to us, ignored — as the RFC tells a player to do
  }
  if (pending) return fail(error, all.size(), "#EXT-X-STREAM-INF without a URL"), std::nullopt;
  if (p.variants.empty()) return fail(error, all.size(), "no #EXT-X-STREAM-INF: not a master playlist"), std::nullopt;
  return p;
}

// ----------------------------------------------------------------- media
std::optional<MediaPlaylist> parse_media(std::string_view text, std::string* error) {
  MediaPlaylist p;
  auto all = lines(text);
  if (all.empty() || all[0] != "#EXTM3U") return fail(error, 1, "a playlist starts with #EXTM3U"), std::nullopt;

  // What the tags before a URL line said about the segment it names.
  bool have_extinf = false, have_target = false, range_has_offset = false;
  Segment next;
  std::string last_range_uri;
  uint64_t last_range_end = 0;

  for (size_t n = 1; n < all.size(); n++) {
    std::string_view line = all[n], name, value;
    size_t number = n + 1;
    if (line.empty()) continue;
    if (p.ended) return fail(error, number, "something after #EXT-X-ENDLIST"), std::nullopt;

    if (!tag(line, name, value)) {
      if (line[0] == '#') continue;
      if (!have_extinf) return fail(error, number, "a segment URL without #EXTINF before it"), std::nullopt;
      next.uri = std::string(line);
      next.sequence = p.media_sequence + p.segments.size();
      next.start = p.duration();
      if (next.range) {
        if (!range_has_offset) {  // "continues where the previous range of this URL ended"
          if (last_range_uri != next.uri) return fail(error, number, "a byte range without offset needs a previous range of the same URL"), std::nullopt;
          next.range->offset = last_range_end;
        }
        last_range_uri = next.uri;
        last_range_end = next.range->offset + next.range->length;
      }
      p.segments.push_back(next);
      next = Segment();
      have_extinf = false;
      continue;
    }

    uint64_t u = 0;
    if (name == "EXT-X-VERSION") {
      if (!integer(value, u)) return fail(error, number, "bad version"), std::nullopt;
      p.version = int(u);
    } else if (name == "EXT-X-TARGETDURATION") {
      if (!integer(value, u)) return fail(error, number, "EXT-X-TARGETDURATION is a whole number of seconds"), std::nullopt;
      p.target_duration = uint32_t(u);
      have_target = true;
    } else if (name == "EXT-X-MEDIA-SEQUENCE") {
      if (!integer(value, u)) return fail(error, number, "bad media sequence"), std::nullopt;
      if (!p.segments.empty()) return fail(error, number, "EXT-X-MEDIA-SEQUENCE must come before the first segment"), std::nullopt;
      p.media_sequence = u;
    } else if (name == "EXT-X-PLAYLIST-TYPE") {
      if (value != "VOD" && value != "EVENT") return fail(error, number, "EXT-X-PLAYLIST-TYPE is VOD or EVENT"), std::nullopt;
      p.type = std::string(value);
    } else if (name == "EXT-X-INDEPENDENT-SEGMENTS") {
      p.independent_segments = true;
    } else if (name == "EXT-X-ENDLIST") {
      p.ended = true;
    } else if (name == "EXT-X-MAP") {
      auto a = parse_attributes(value);
      const std::string* s = a ? find(*a, "URI") : nullptr;
      if (!s) return fail(error, number, "EXT-X-MAP needs URI"), std::nullopt;
      p.map_uri = *s;
      if ((s = find(*a, "BYTERANGE"))) {
        ByteRange r;
        bool has_offset;
        if (!byte_range(*s, r, has_offset)) return fail(error, number, "bad BYTERANGE"), std::nullopt;
        p.map_range = r;
      }
    } else if (name == "EXTINF") {
      // "<duration>,<title>": the title is optional, the comma is not always there.
      std::string_view d = value.substr(0, value.find(','));
      if (!decimal(d, next.duration)) return fail(error, number, "EXTINF needs a duration in seconds"), std::nullopt;
      have_extinf = true;
    } else if (name == "EXT-X-BYTERANGE") {
      ByteRange r;
      if (!byte_range(value, r, range_has_offset)) return fail(error, number, "bad EXT-X-BYTERANGE"), std::nullopt;
      next.range = r;
    } else if (name == "EXT-X-DISCONTINUITY") {
      next.discontinuity = true;
    } else if (name == "EXT-X-GAP") {
      next.gap = true;
    } else if (name == "EXT-X-STREAM-INF") {
      return fail(error, number, "a master playlist tag in a media playlist"), std::nullopt;
    }
  }
  if (have_extinf) return fail(error, all.size(), "#EXTINF without a segment URL"), std::nullopt;
  if (!have_target) return fail(error, all.size(), "a media playlist needs #EXT-X-TARGETDURATION"), std::nullopt;
  // RFC 8216 §4.3.3.1: each EXTINF, rounded to the nearest whole second, must not exceed the target duration.
  for (const Segment& s : p.segments)
    if (std::llround(s.duration) > int64_t(p.target_duration))
      return fail(error, all.size(), "segment " + std::to_string(s.sequence) + " lasts " + std::to_string(s.duration) +
                                         " s, longer than the target duration " + std::to_string(p.target_duration)),
             std::nullopt;
  return p;
}

}  // namespace wr::hls
