// mpd.cpp — Step C1.7: read a DASH manifest and compute its segments. See mpd.h.

#include "dash/mpd.h"

#include <cmath>
#include <cstdlib>

#include "dash/xml.h"

namespace wr::dash {

namespace {

constexpr size_t kMaxSegments = 200000;  // an r="4000000000" must not make us build a list that long

template <class T>
std::optional<T> fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return std::nullopt;
}

bool bad(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

bool integer(std::string_view s, uint64_t& out) {
  if (s.empty() || s.size() > 19) return false;
  out = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    out = out * 10 + uint64_t(c - '0');
  }
  return true;
}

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

// An optional attribute holding a whole number. False only if present and malformed.
bool number_attribute(const XmlElement& e, std::string_view name, uint64_t& out) {
  const std::string* s = e.attribute(name);
  return !s || integer(*s, out);
}

// Inner SegmentTemplate over outer: attribute by attribute; a timeline replaces a timeline.
bool merge_template(const XmlElement& parent, SegmentTemplate& t, std::string* error) {
  const XmlElement* e = parent.child("SegmentTemplate");
  if (!e) return true;
  t.present = true;
  if (const std::string* s = e->attribute("media")) t.media = *s;
  if (const std::string* s = e->attribute("initialization")) t.initialization = *s;
  if (!number_attribute(*e, "timescale", t.timescale) || !number_attribute(*e, "duration", t.duration) ||
      !number_attribute(*e, "startNumber", t.start_number) ||
      !number_attribute(*e, "presentationTimeOffset", t.presentation_time_offset))
    return bad(error, "SegmentTemplate: timescale, duration, startNumber and presentationTimeOffset are whole numbers");
  if (t.timescale == 0) return bad(error, "SegmentTemplate: timescale 0");

  if (const XmlElement* timeline = e->child("SegmentTimeline")) {
    t.timeline.clear();
    for (const XmlElement& s : timeline->children) {
      if (s.name != "S") continue;
      TimelineEntry entry;
      const std::string* d = s.attribute("d");
      if (!d || !integer(*d, entry.d) || entry.d == 0) return bad(error, "SegmentTimeline: every <S> needs a duration d > 0");
      if (const std::string* ts = s.attribute("t")) {
        if (!integer(*ts, entry.t)) return bad(error, "SegmentTimeline: bad t");
        entry.has_t = true;
      }
      if (const std::string* r = s.attribute("r")) {
        uint64_t n = 0;
        if (*r == "-1") entry.r = -1;
        else if (integer(*r, n) && n < kMaxSegments) entry.r = int64_t(n);
        else return bad(error, "SegmentTimeline: bad repeat count r=\"" + *r + "\"");
      }
      t.timeline.push_back(entry);
    }
    if (t.timeline.empty()) return bad(error, "SegmentTimeline without <S>");
  }
  return true;
}

}  // namespace

// P[nD][T[nH][nM][n[.n]S]]
std::optional<double> parse_duration(std::string_view s) {
  if (s.empty() || s[0] != 'P') return std::nullopt;
  double seconds = 0;
  bool in_time = false, any = false;
  int last_rank = 0;
  size_t i = 1;
  while (i < s.size()) {
    if (s[i] == 'T') {
      if (in_time) return std::nullopt;
      in_time = true;
      i++;
      continue;
    }
    size_t start = i;
    while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.')) i++;
    double value = 0;
    if (i == s.size() || !decimal(s.substr(start, i - start), value)) return std::nullopt;
    char unit = s[i++];
    int rank;  // units come in this order, each at most once
    if (!in_time && unit == 'D') seconds += value * 86400, rank = 1;
    else if (in_time && unit == 'H') seconds += value * 3600, rank = 2;
    else if (in_time && unit == 'M') seconds += value * 60, rank = 3;
    else if (in_time && unit == 'S') seconds += value, rank = 4;
    else return std::nullopt;  // years and months have no fixed length: not accepted
    if (rank <= last_rank) return std::nullopt;
    last_rank = rank;
    any = true;
  }
  return any ? std::optional<double>(seconds) : std::nullopt;
}

std::optional<Mpd> parse_mpd(std::string_view text, std::string* error) {
  auto root = parse_xml(text, error);
  if (!root) return std::nullopt;
  if (root->name != "MPD") return fail<Mpd>(error, "the root element is <" + root->name + ">, not <MPD>");

  Mpd mpd;
  if (const std::string* s = root->attribute("type")) {
    if (*s != "static" && *s != "dynamic") return fail<Mpd>(error, "MPD type is static or dynamic");
    mpd.dynamic = *s == "dynamic";
  }
  auto duration_attribute = [&](const XmlElement& e, std::string_view name, double& out) {
    const std::string* s = e.attribute(name);
    if (!s) return true;
    auto d = parse_duration(*s);
    if (!d) return bad(error, std::string(name) + "=\"" + *s + "\" is not a duration (PT...S)");
    out = *d;
    return true;
  };
  if (!duration_attribute(*root, "mediaPresentationDuration", mpd.duration) ||
      !duration_attribute(*root, "minBufferTime", mpd.min_buffer_time))
    return std::nullopt;
  if (const std::string* s = root->attribute("profiles")) mpd.profiles = *s;
  if (const std::string* s = root->attribute("availabilityStartTime")) mpd.availability_start_time = *s;
  if (const std::string* s = root->attribute("publishTime")) mpd.publish_time = *s;
  if (root->attribute("minimumUpdatePeriod") && !duration_attribute(*root, "minimumUpdatePeriod", mpd.minimum_update_period))
    return std::nullopt;
  if (root->attribute("suggestedPresentationDelay") &&
      !duration_attribute(*root, "suggestedPresentationDelay", mpd.suggested_presentation_delay))
    return std::nullopt;
  if (const XmlElement* timing = root->child("UTCTiming")) {
    if (const std::string* s = timing->attribute("schemeIdUri")) mpd.utc_timing_scheme = *s;
    if (const std::string* s = timing->attribute("value")) mpd.utc_timing_value = *s;
  }
  if (const XmlElement* base = root->child("BaseURL")) mpd.base_url = base->text;

  for (const XmlElement& pe : root->children) {
    if (pe.name != "Period") continue;
    Period period;
    if (const std::string* s = pe.attribute("id")) period.id = *s;
    period.has_start = pe.attribute("start") != nullptr;
    if (!duration_attribute(pe, "start", period.start) || !duration_attribute(pe, "duration", period.duration)) return std::nullopt;
    SegmentTemplate period_template;
    if (!merge_template(pe, period_template, error)) return std::nullopt;

    for (const XmlElement& ae : pe.children) {
      if (ae.name != "AdaptationSet") continue;
      AdaptationSet set;
      std::string set_mime, set_codecs;
      if (const std::string* s = ae.attribute("mimeType")) set_mime = *s;
      if (const std::string* s = ae.attribute("codecs")) set_codecs = *s;
      if (const std::string* s = ae.attribute("contentType")) set.content_type = *s;
      // startWithSAP: every SEGMENT starts with a stream access point (1 = a keyframe, 2 = one
      // with B-frames shown before it). subsegmentStartsWithSAP says the same of the sub-segments
      // a sidx describes — on-demand manifests (like Akamai's) set that one.
      // startWithSAP wins when both are present; it may also sit on each Representation.
      auto keyframe_sap = [](const std::string* s) { return s && (*s == "1" || *s == "2"); };
      const std::string* sap = ae.attribute("startWithSAP");
      if (!sap) sap = ae.attribute("subsegmentStartsWithSAP");
      set.starts_with_keyframe = keyframe_sap(sap);
      bool every_representation_sap = true, any_representation = false;
      uint64_t set_width = 0, set_height = 0;
      if (!number_attribute(ae, "width", set_width) || !number_attribute(ae, "height", set_height))
        return fail<Mpd>(error, "AdaptationSet: bad width or height");
      SegmentTemplate set_template = period_template;
      if (!merge_template(ae, set_template, error)) return std::nullopt;

      for (const XmlElement& re : ae.children) {
        if (re.name != "Representation") continue;
        Representation r;
        r.mime_type = set_mime;
        r.codecs = set_codecs;
        if (const std::string* s = re.attribute("id")) r.id = *s;
        if (const std::string* s = re.attribute("mimeType")) r.mime_type = *s;
        if (const std::string* s = re.attribute("codecs")) r.codecs = *s;
        uint64_t bandwidth = 0, width = set_width, height = set_height;
        if (!re.attribute("bandwidth") || !number_attribute(re, "bandwidth", bandwidth))
          return fail<Mpd>(error, "Representation " + r.id + " needs bandwidth");
        if (!number_attribute(re, "width", width) || !number_attribute(re, "height", height))
          return fail<Mpd>(error, "Representation " + r.id + ": bad width or height");
        r.bandwidth = uint32_t(bandwidth);
        r.width = uint32_t(width);
        r.height = uint32_t(height);
        r.segments = set_template;
        if (!merge_template(re, r.segments, error)) return std::nullopt;
        any_representation = true;
        if (!keyframe_sap(re.attribute("startWithSAP"))) every_representation_sap = false;
        set.representations.push_back(std::move(r));
      }
      if (!sap && any_representation && every_representation_sap) set.starts_with_keyframe = true;
      if (set.content_type.empty() && !set.representations.empty()) {  // "video/mp4" -> "video"
        const std::string& m = set.representations[0].mime_type;
        set.content_type = m.substr(0, m.find('/'));
      }
      period.sets.push_back(std::move(set));
    }
    mpd.periods.push_back(std::move(period));
  }
  if (mpd.periods.empty()) return fail<Mpd>(error, "an MPD needs at least one Period");
  // One Period without its own duration lasts as long as the presentation.
  if (mpd.periods.size() == 1 && mpd.periods[0].duration == 0 && mpd.duration > mpd.periods[0].start)
    mpd.periods[0].duration = mpd.duration - mpd.periods[0].start;
  return mpd;
}

std::optional<std::string> expand_template(std::string_view pattern, const Representation& r, uint64_t number, uint64_t time,
                                           std::string* error) {
  std::string out;
  size_t i = 0;
  while (i < pattern.size()) {
    if (pattern[i] != '$') {
      out += pattern[i++];
      continue;
    }
    size_t end = pattern.find('$', i + 1);
    if (end == std::string_view::npos) return fail<std::string>(error, "template: '$' without a closing '$'");
    std::string_view id = pattern.substr(i + 1, end - i - 1);
    i = end + 1;
    if (id.empty()) {  // "$$"
      out += '$';
      continue;
    }
    // optional width: Number%05d
    size_t width = 0;
    size_t percent = id.find('%');
    if (percent != std::string_view::npos) {
      std::string_view format = id.substr(percent + 1);
      uint64_t w = 0;
      if (format.size() < 3 || format[0] != '0' || format.back() != 'd' || !integer(format.substr(1, format.size() - 2), w) || w > 20)
        return fail<std::string>(error, "template: only the %0<width>d format is defined, not %" + std::string(format));
      width = size_t(w);
      id = id.substr(0, percent);
    }
    std::string value;
    if (id == "RepresentationID") {
      if (width) return fail<std::string>(error, "template: $RepresentationID$ takes no format");
      value = r.id;
    } else if (id == "Number") {
      value = std::to_string(number);
    } else if (id == "Time") {
      value = std::to_string(time);
    } else if (id == "Bandwidth") {
      value = std::to_string(r.bandwidth);
    } else {
      return fail<std::string>(error, "template: unknown identifier $" + std::string(id) + "$");
    }
    if (value.size() < width) out.append(width - value.size(), '0');
    out += value;
  }
  return out;
}

std::optional<std::vector<SegmentRef>> list_segments(const Representation& r, double period_duration, std::string* error) {
  using List = std::vector<SegmentRef>;
  const SegmentTemplate& t = r.segments;
  if (!t.present) return fail<List>(error, "Representation " + r.id + " has no SegmentTemplate (SegmentList and SegmentBase are not read)");
  List out;
  auto add = [&](uint64_t number, uint64_t time, uint64_t ticks) {
    auto url = expand_template(t.media, r, number, time, error);
    if (!url) return false;
    SegmentRef s;
    s.url = *url;
    s.number = number;
    s.time = time;
    s.start = (double(time) - double(t.presentation_time_offset)) / double(t.timescale);
    s.duration = double(ticks) / double(t.timescale);
    out.push_back(std::move(s));
    return true;
  };
  const double end_ticks = period_duration > 0 ? period_duration * double(t.timescale) + double(t.presentation_time_offset) : 0;

  if (!t.timeline.empty()) {
    // The real durations. Each entry: 1 + r segments of d ticks, from t (or from where the last one ended).
    uint64_t time = 0, number = t.start_number;
    for (size_t k = 0; k < t.timeline.size(); k++) {
      const TimelineEntry& e = t.timeline[k];
      if (e.has_t) {
        if (k > 0 && e.t < time) return fail<List>(error, "SegmentTimeline: <S t=\"" + std::to_string(e.t) + "\"> starts before the previous segment ends (" + std::to_string(time) + ")");
        time = e.t;
      }
      int64_t repeats = e.r;
      if (repeats < 0) {  // up to the next entry's t, or the end of the Period
        double until = k + 1 < t.timeline.size() && t.timeline[k + 1].has_t ? double(t.timeline[k + 1].t) : end_ticks;
        if (until <= double(time)) return fail<List>(error, "SegmentTimeline: r=\"-1\" needs a following <S t=...> or a Period duration");
        repeats = int64_t(std::ceil((until - double(time)) / double(e.d))) - 1;
      }
      for (int64_t n = 0; n <= repeats; n++) {
        if (out.size() >= kMaxSegments) return fail<List>(error, "more than " + std::to_string(kMaxSegments) + " segments");
        if (!add(number++, time, e.d)) return std::nullopt;
        time += e.d;
      }
    }
    return out;
  }

  // One fixed duration: the count comes from the Period's length.
  if (t.duration == 0) return fail<List>(error, "SegmentTemplate has neither duration nor SegmentTimeline");
  if (period_duration <= 0) return fail<List>(error, "a fixed segment duration needs the Period's duration to know where the list ends");
  double count = std::ceil(period_duration * double(t.timescale) / double(t.duration) - 1e-9);
  if (count > double(kMaxSegments)) return fail<List>(error, "more than " + std::to_string(kMaxSegments) + " segments");
  for (uint64_t n = 0; n < uint64_t(count); n++) {
    uint64_t time = t.presentation_time_offset + n * t.duration;
    if (!add(t.start_number + n, time, t.duration)) return std::nullopt;
    // The last segment is as long as what is left of the Period.
    if (out.back().start + out.back().duration > period_duration) out.back().duration = period_duration - out.back().start;
  }
  return out;
}

}  // namespace wr::dash
