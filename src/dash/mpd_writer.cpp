// mpd_writer.cpp — Step C1.12: DASH manifests as text. See mpd_writer.h.

#include "dash/mpd_writer.h"

namespace wr::dash {

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

// An attribute value: the five characters XML gives a meaning to are escaped.
std::string escape(const std::string& s) {
  std::string out;
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out += c;
    }
  }
  return out;
}

std::string attribute(const char* name, const std::string& value) { return std::string(" ") + name + "=\"" + escape(value) + "\""; }
std::string attribute(const char* name, uint64_t value) { return std::string(" ") + name + "=\"" + std::to_string(value) + "\""; }

std::string milliseconds_as_duration(uint64_t ms) {
  std::string fraction = std::to_string(ms % 1000);
  return "PT" + std::to_string(ms / 1000) + "." + std::string(3 - fraction.size(), '0') + fraction + "S";
}

// Days since 1970-01-01 → year, month, day (proleptic Gregorian), integers only.
// (Howard Hinnant's civil_from_days: no time zone database, no gmtime, the same on every platform.)
void civil_from_days(int64_t days, int64_t& year, unsigned& month, unsigned& day) {
  days += 719468;
  const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const unsigned day_of_era = unsigned(days - era * 146097);
  const unsigned year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
  const unsigned day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
  const unsigned mp = (5 * day_of_year + 2) / 153;
  day = day_of_year - (153 * mp + 2) / 5 + 1;
  month = mp < 10 ? mp + 3 : mp - 9;
  year = int64_t(year_of_era) + era * 400 + (month <= 2 ? 1 : 0);
}

std::string two(unsigned v) { return (v < 10 ? "0" : "") + std::to_string(v); }

}  // namespace

std::string format_date_time(int64_t unix_ms) {
  int64_t seconds = unix_ms >= 0 ? unix_ms / 1000 : (unix_ms - 999) / 1000;  // floor
  unsigned ms = unsigned(unix_ms - seconds * 1000);
  int64_t days = seconds >= 0 ? seconds / 86400 : (seconds - 86399) / 86400;
  unsigned in_day = unsigned(seconds - days * 86400);
  int64_t year;
  unsigned month, day;
  civil_from_days(days, year, month, day);
  std::string fraction = std::to_string(ms);
  return std::to_string(year) + "-" + two(month) + "-" + two(day) + "T" + two(in_day / 3600) + ":" + two(in_day / 60 % 60) +
         ":" + two(in_day % 60) + "." + std::string(3 - fraction.size(), '0') + fraction + "Z";
}

std::string format_duration(uint64_t ticks, uint32_t timescale, bool round_up) {
  if (timescale == 0) return "PT0.000S";
  uint64_t whole = ticks / timescale, rest = ticks % timescale;
  uint64_t ms = round_up ? (rest * 1000 + timescale - 1) / timescale : (rest * 1000 + timescale / 2) / timescale;
  return milliseconds_as_duration(whole * 1000 + ms);
}

bool MpdWriter::add_segment(uint64_t start, uint64_t duration) {
  if (duration == 0) return false;
  if (!segments_.empty() && start < segments_.back().start + segments_.back().duration) return false;
  segments_.push_back({start, duration});
  return true;
}

bool MpdWriter::write(MpdType type, SegmentTiming timing, int64_t publish_ms, std::string& out, std::string* error) const {
  const MpdConfig& c = config_;
  const bool dynamic = type == MpdType::dynamic_presentation;
  const bool nominal = timing == SegmentTiming::nominal_duration;
  // On an epoch timeline a live MPD anchors media time 0 at 1970 (C1.15c).
  const bool epoch = dynamic && c.epoch_timeline;
  const uint64_t pto = epoch ? 0 : c.presentation_time_offset;
  const uint64_t start_number = epoch && nominal ? 0 : c.start_number;
  if (c.codecs.empty() || c.bandwidth == 0) return fail(error, "the Representation needs codecs and bandwidth");
  if (c.initialization.empty() || c.media.empty()) return fail(error, "initialization and media URL patterns are needed");
  if (c.timescale == 0) return fail(error, "timescale 0");
  if (dynamic && !epoch && c.availability_start_ms <= 0) return fail(error, "a dynamic MPD needs availabilityStartTime: the wall-clock time of its start");
  if (dynamic && c.minimum_update_period_ms == 0)
    return fail(error, "a dynamic MPD needs minimumUpdatePeriod: one that is never refetched and states no end never ends");
  if (dynamic && publish_ms <= 0) return fail(error, "a dynamic MPD needs publishTime");
  if (nominal && c.nominal_duration == 0) return fail(error, "a nominal segment duration of 0");
  if (!dynamic && segments_.empty()) return fail(error, "a static MPD needs at least one segment: its duration comes from them");
  if (timing == SegmentTiming::timeline && segments_.empty()) return fail(error, "a timeline needs at least one segment");
  if (!segments_.empty() && segments_.front().start < pto)
    return fail(error, "the first segment starts before presentationTimeOffset");
  if (nominal) {
    // A player puts segment number N at PTO + (N − startNumber) × duration. DASH lets a segment
    // start at most half a duration from there; beyond that it fetches the wrong piece.
    for (size_t k = 0; k < segments_.size(); k++) {
      const uint64_t place = pto + (c.start_number + k - start_number) * c.nominal_duration, start = segments_[k].start;
      const uint64_t off = start > place ? start - place : place - start;
      if (c.nominal_max_offset ? off > c.nominal_max_offset : 2 * off > c.nominal_duration)
        return fail(error, "segment " + std::to_string(c.start_number + k) + " starts " + std::to_string(off) +
                               " ticks from its nominal place: more than " +
                               (c.nominal_max_offset ? std::to_string(c.nominal_max_offset) + " ticks" : std::string("half a duration")) +
                               " — use a timeline");
    }
    // Starts alone do not show a last segment that runs over two places (its keyframe came late or
    // never): the player counts ceil(total / duration) segments, so the MPD would hide its end.
    if (c.nominal_max_offset && !segments_.empty()) {
      const size_t k = segments_.size() - 1;
      const uint64_t place_end = pto + (c.start_number + k + 1 - start_number) * c.nominal_duration;
      const uint64_t end = segments_[k].start + segments_[k].duration;
      if (end > place_end + c.nominal_max_offset)
        return fail(error, "the last segment ends " + std::to_string(end - place_end) +
                               " ticks after its nominal end: more than " + std::to_string(c.nominal_max_offset) +
                               " ticks — use a timeline");
    }
  }

  std::string s = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  s += "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\"";
  s += attribute("profiles", c.profiles);
  s += attribute("type", dynamic ? "dynamic" : "static");
  if (dynamic) {
    s += attribute("availabilityStartTime", format_date_time(epoch ? 0 : c.availability_start_ms));
    if (c.minimum_update_period_ms) s += attribute("minimumUpdatePeriod", milliseconds_as_duration(c.minimum_update_period_ms));
    if (c.suggested_presentation_delay_ms)
      s += attribute("suggestedPresentationDelay", milliseconds_as_duration(c.suggested_presentation_delay_ms));
  } else {
    // The whole presentation: from the Period's start to the end of the last segment.
    const Segment& last = segments_.back();
    const uint64_t end = last.start + last.duration - c.presentation_time_offset;
    if (timing == SegmentTiming::timeline) {
      // Rounded UP, so a player never treats the last frames as lying beyond the end.
      s += attribute("mediaPresentationDuration", format_duration(end, c.timescale, true));
    } else {
      // With one nominal duration a player COUNTS the segments: ceil(total / duration). The total
      // must make that count exactly the segments written: above (n−1) durations, at most n.
      const uint64_t n = segments_.size(), ts = c.timescale;
      const uint64_t lowest = (n - 1) * c.nominal_duration * 1000 / ts + 1, highest = n * c.nominal_duration * 1000 / ts;
      uint64_t ms = (end * 1000 + ts - 1) / ts;
      if (ms > highest) ms = highest;  // e.g. 29.97 fps: 6.006 s segments under a 6 s duration
      if (ms < lowest) ms = lowest;
      s += attribute("mediaPresentationDuration", milliseconds_as_duration(ms));
    }
  }
  if (publish_ms > 0) s += attribute("publishTime", format_date_time(publish_ms));
  s += attribute("minBufferTime", milliseconds_as_duration(c.min_buffer_ms));
  s += ">\n";

  s += " <Period id=\"0\" start=\"PT0S\">\n";
  std::string content_type = c.mime_type.substr(0, c.mime_type.find('/'));
  s += "  <AdaptationSet" + attribute("id", c.adaptation_set_id) + attribute("contentType", content_type) +
       attribute("mimeType", c.mime_type) + " segmentAlignment=\"true\" startWithSAP=\"1\">\n";
  s += "   <Representation" + attribute("id", c.representation_id);
  if (c.mime_type_on_representation) s += attribute("mimeType", c.mime_type);
  s += attribute("codecs", c.codecs) + attribute("bandwidth", c.bandwidth);
  if (c.width && c.height) s += attribute("width", c.width) + attribute("height", c.height);
  if (c.frame_rate_milli)
    s += attribute("frameRate", c.frame_rate_milli % 1000 == 0 ? std::to_string(c.frame_rate_milli / 1000)
                                                                 : std::to_string(c.frame_rate_milli) + "/1000");
  s += ">\n";

  s += "    <SegmentTemplate" + attribute("timescale", c.timescale) + attribute("initialization", c.initialization) +
       attribute("media", c.media) + attribute("startNumber", start_number);
  if (pto) s += attribute("presentationTimeOffset", pto);
  if (nominal) {
    s += attribute("duration", c.nominal_duration) + "/>\n";
  } else {
    // One <S> per run of segments that follow each other without a gap and last the same:
    // t on the first and after every gap, r = how many MORE of the same follow.
    s += ">\n     <SegmentTimeline>\n";
    uint64_t expected_start = 0;
    for (size_t i = 0; i < segments_.size();) {
      const Segment& first = segments_[i];
      size_t j = i + 1;
      while (j < segments_.size() && segments_[j].duration == first.duration &&
             segments_[j].start == segments_[j - 1].start + segments_[j - 1].duration)
        j++;
      s += "      <S";
      if (i == 0 || first.start != expected_start) s += attribute("t", first.start);
      s += attribute("d", first.duration);
      if (j - i > 1) s += attribute("r", uint64_t(j - i - 1));
      s += "/>\n";
      expected_start = segments_[j - 1].start + segments_[j - 1].duration;
      i = j;
    }
    s += "     </SegmentTimeline>\n    </SegmentTemplate>\n";
  }
  s += "   </Representation>\n  </AdaptationSet>\n </Period>\n";
  if (dynamic && !c.utc_timing_value.empty())
    s += " <UTCTiming" + attribute("schemeIdUri", c.utc_timing_scheme) + attribute("value", c.utc_timing_value) + "/>\n";
  s += "</MPD>\n";
  out = s;
  return true;
}

}  // namespace wr::dash
