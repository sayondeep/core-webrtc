// Step C1.12 — writing DASH manifests (src/dash/mpd_writer.h). Everything
// written is read back with the C1.7 reader, which computes the segment list
// a player would compute.

#include <string>
#include <vector>

#include "core/bytes.h"
#include "dash/mpd.h"
#include "dash/mpd_writer.h"
#include "hls/playlist.h"
#include "hls/playlist_writer.h"
#include "mp4/sample_table.h"
#include "mp4/segmenter.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::dash;

TEST(dash_wall_clock_times_are_written_in_utc_without_a_time_library) {
  CHECK_EQ(format_date_time(0), "1970-01-01T00:00:00.000Z");
  CHECK_EQ(format_date_time(1764756930250), "2025-12-03T10:15:30.250Z");
  CHECK_EQ(format_date_time(1709208000123), "2024-02-29T12:00:00.123Z");  // a leap day
  CHECK_EQ(format_date_time(-1), "1969-12-31T23:59:59.999Z");             // before 1970 too

  CHECK_EQ(format_duration(540000, 90000), "PT6.000S");
  CHECK_EQ(format_duration(546000, 90000), "PT6.067S");        // 6.0667 s, to the nearest ms
  CHECK_EQ(format_duration(545955, 90000), "PT6.066S");
  CHECK_EQ(format_duration(545955, 90000, true), "PT6.067S");  // rounded up: a total that must cover the media
  CHECK_EQ(format_duration(1, 90000, true), "PT0.001S");
  CHECK(*parse_duration(format_duration(546000, 90000)) == 6.067);  // the C1.7 reader agrees
}

static MpdConfig video() {
  MpdConfig c;
  c.codecs = "avc1.42C015";
  c.bandwidth = 75046;
  c.width = 320;
  c.height = 240;
  c.frame_rate_milli = 30000;
  c.initialization = "video/video.init";
  c.media = "video/segment_$Number$.m4s";
  c.start_number = 1001;
  c.nominal_duration = 180000;  // 2 s at 90000
  return c;
}

// Four segments as the segmenter makes them: 2.0667, 2.0, 2.0 and 1.9333 s.
static MpdWriter four_segments(const MpdConfig& c = video()) {
  MpdWriter w(c);
  w.add_segment(0, 186000);
  w.add_segment(186000, 180000);
  w.add_segment(366000, 180000);
  w.add_segment(546000, 174000);
  return w;
}

TEST(dash_static_manifest_lists_every_segment_in_a_timeline) {
  MpdWriter w = four_segments();
  std::string text, error;
  CHECK(w.write(MpdType::static_presentation, SegmentTiming::timeline, 1764756930250, text, &error));
  CHECK_EQ(error, "");
  CHECK_EQ(text,
           "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" type=\"static\""
           " mediaPresentationDuration=\"PT8.000S\" publishTime=\"2025-12-03T10:15:30.250Z\" minBufferTime=\"PT2.000S\">\n"
           " <Period id=\"0\" start=\"PT0S\">\n"
           "  <AdaptationSet id=\"0\" contentType=\"video\" mimeType=\"video/mp4\" segmentAlignment=\"true\" startWithSAP=\"1\">\n"
           "   <Representation id=\"video\" codecs=\"avc1.42C015\" bandwidth=\"75046\" width=\"320\" height=\"240\" frameRate=\"30\">\n"
           "    <SegmentTemplate timescale=\"90000\" initialization=\"video/video.init\" media=\"video/segment_$Number$.m4s\" startNumber=\"1001\">\n"
           "     <SegmentTimeline>\n"
           "      <S t=\"0\" d=\"186000\"/>\n"
           "      <S d=\"180000\" r=\"1\"/>\n"   // two of 2.0 s, back to back: one entry, one repeat
           "      <S d=\"174000\"/>\n"
           "     </SegmentTimeline>\n"
           "    </SegmentTemplate>\n"
           "   </Representation>\n"
           "  </AdaptationSet>\n"
           " </Period>\n"
           "</MPD>\n");

  // The C1.7 reader computes the same four segments a player would.
  auto mpd = parse_mpd(text, &error);
  CHECK_EQ(error, "");
  if (!mpd) return;
  CHECK(!mpd->dynamic);
  CHECK(mpd->duration == 8.0);
  const AdaptationSet& set = mpd->periods[0].sets[0];
  CHECK(set.starts_with_keyframe);  // startWithSAP="1", read with the fixed attribute name
  auto list = list_segments(set.representations[0], mpd->periods[0].duration, &error);
  CHECK(list && list->size() == 4);
  if (!list || list->size() != 4) return;
  CHECK_EQ((*list)[0].url, "video/segment_1001.m4s");
  CHECK_EQ((*list)[3].url, "video/segment_1004.m4s");
  CHECK_EQ((*list)[2].time, uint64_t(366000));  // = that segment's tfdt
  CHECK((*list)[3].duration > 1.9333 && (*list)[3].duration < 1.9334);
}

TEST(dash_dynamic_manifest_anchors_the_timeline_on_the_wall_clock) {
  MpdConfig c = video();
  c.availability_start_ms = 1764756930250;
  c.minimum_update_period_ms = 2000;
  c.suggested_presentation_delay_ms = 6000;
  c.utc_timing_value = "https://time.example.com/?iso";  // scheme: http-iso, the default
  MpdWriter w(c);  // no segment yet: the start of a live recording
  std::string text, error;
  CHECK(w.write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, 1764756930250, text, &error));
  CHECK_EQ(error, "");
  CHECK(text.find(" type=\"dynamic\" availabilityStartTime=\"2025-12-03T10:15:30.250Z\" minimumUpdatePeriod=\"PT2.000S\""
                  " suggestedPresentationDelay=\"PT6.000S\" publishTime=\"2025-12-03T10:15:30.250Z\"") != std::string::npos);
  CHECK(text.find("mediaPresentationDuration") == std::string::npos);  // live: the length is not known
  CHECK(text.find(" startNumber=\"1001\" duration=\"180000\"/>") != std::string::npos);
  CHECK(text.find("<SegmentTimeline>") == std::string::npos);
  CHECK(text.find("<UTCTiming schemeIdUri=\"urn:mpeg:dash:utc:http-iso:2014\" value=\"https://time.example.com/?iso\"/>") !=
        std::string::npos);

  auto mpd = parse_mpd(text, &error);
  CHECK_EQ(error, "");
  if (!mpd) return;
  CHECK(mpd->dynamic);
  CHECK_EQ(mpd->availability_start_time, "2025-12-03T10:15:30.250Z");
  CHECK(mpd->minimum_update_period == 2.0);
  CHECK(mpd->suggested_presentation_delay == 6.0);
  CHECK(mpd->periods[0].has_start);  // dash.js rejects a dynamic MPD whose Period has no @start
  CHECK_EQ(mpd->periods[0].id, "0");
  CHECK_EQ(mpd->utc_timing_value, "https://time.example.com/?iso");
  // A player computes segment k from the clock: 16 s → (16 / 2) = segment 1001 + 8.
  auto list = list_segments(mpd->periods[0].sets[0].representations[0], 20.0, &error);
  CHECK(list && list->size() == 10 && (*list)[8].url == "video/segment_1009.m4s" && (*list)[8].start == 16.0);

  // Another time source: http-head on the MPD's own URL — the player reads the server's Date header.
  c.utc_timing_scheme = "urn:mpeg:dash:utc:http-head:2014";
  c.utc_timing_value = "index.mpd";
  c.suggested_presentation_delay_ms = 0;
  CHECK(MpdWriter(c).write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, 1764756930250, text));
  CHECK(text.find("<UTCTiming schemeIdUri=\"urn:mpeg:dash:utc:http-head:2014\" value=\"index.mpd\"/>") != std::string::npos);
  CHECK(text.find("suggestedPresentationDelay") == std::string::npos);

  // Found in review: a dynamic MPD that is never refetched and states no end describes a
  // presentation that never ends (DASH-IF IOP) — refused, as is one without publishTime.
  c.minimum_update_period_ms = 0;
  CHECK(!MpdWriter(c).write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, 1764756930250, text, &error));
  CHECK(error.find("needs minimumUpdatePeriod") != std::string::npos);
  c.minimum_update_period_ms = 2000;
  CHECK(!MpdWriter(c).write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, 0, text, &error));
  CHECK(error.find("needs publishTime") != std::string::npos);
}

TEST(dash_every_combination_of_type_and_timing) {
  MpdConfig c = video();
  c.availability_start_ms = 1764756930250;
  c.minimum_update_period_ms = 2000;
  MpdWriter w = four_segments(c);
  for (MpdType type : {MpdType::static_presentation, MpdType::dynamic_presentation})
    for (SegmentTiming timing : {SegmentTiming::nominal_duration, SegmentTiming::timeline}) {
      std::string text, error;
      CHECK(w.write(type, timing, 1764756930250, text, &error));
      auto mpd = parse_mpd(text, &error);
      CHECK(mpd.has_value());
      if (!mpd) {
        std::printf("      %s\n", error.c_str());
        continue;
      }
      CHECK(mpd->dynamic == (type == MpdType::dynamic_presentation));
      const SegmentTemplate& t = mpd->periods[0].sets[0].representations[0].segments;
      CHECK((timing == SegmentTiming::timeline) == !t.timeline.empty());
      CHECK((timing == SegmentTiming::nominal_duration) == (t.duration == 180000));
    }
}

TEST(dash_timeline_says_where_a_segment_is_missing) {
  MpdWriter w(video());
  CHECK(w.add_segment(0, 180000));
  CHECK(w.add_segment(360000, 180000));     // 2–4 s never arrived
  CHECK(!w.add_segment(400000, 180000));    // starts before the previous one ends: refused
  CHECK(!w.add_segment(540000, 0));         // lasts no time: refused
  CHECK(w.add_segment(540000, 180000));
  std::string text;
  CHECK(w.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text));
  CHECK(text.find("      <S t=\"0\" d=\"180000\"/>\n"
                  "      <S t=\"360000\" d=\"180000\" r=\"1\"/>\n") != std::string::npos);  // t again after the gap
  auto mpd = parse_mpd(text);
  auto list = mpd ? list_segments(mpd->periods[0].sets[0].representations[0], mpd->periods[0].duration) : std::nullopt;
  CHECK(list && list->size() == 3);
  if (list && list->size() == 3) {
    CHECK((*list)[1].start == 4.0);                       // after the hole
    CHECK_EQ((*list)[1].url, "video/segment_1002.m4s");   // numbers do not skip, times do
  }
}

// C1.25c: mimeType also on the Representation, as FFmpeg writes it; our parser
// (and any player) reads the same Representation.
TEST(dash_mime_type_on_the_representation_too) {
  MpdConfig c = video();
  c.mime_type_on_representation = true;
  MpdWriter w(c);
  w.add_segment(0, 180000);
  std::string text, error;
  CHECK(w.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text, &error));
  CHECK(text.find("<Representation id=\"" + c.representation_id + "\" mimeType=\"video/mp4\"") != std::string::npos);
  CHECK(text.find("<AdaptationSet id=\"0\" contentType=\"video\" mimeType=\"video/mp4\"") != std::string::npos);
  auto mpd = parse_mpd(text);
  CHECK(mpd && mpd->periods.size() == 1 && mpd->periods[0].sets[0].representations.size() == 1);
}

// C1.25c: a nominal MPD only as exact as nominal_max_offset allows (a seeking player lands by it).
TEST(dash_nominal_duration_refused_beyond_the_allowed_offset) {
  MpdConfig c = video();
  c.nominal_duration = 180000;  // 2 s at 90 kHz
  c.nominal_max_offset = 3000;  // one frame at 30 fps
  {
    MpdWriter w(c);
    w.add_segment(0, 183000);       // the second starts one frame late: allowed
    w.add_segment(183000, 177000);
    std::string text, error;
    CHECK(w.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text, &error));
  }
  {
    MpdWriter w(c);
    w.add_segment(0, 186000);       // two frames late: refused, with the reason
    w.add_segment(186000, 174000);
    std::string text, error;
    CHECK(!w.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text, &error));
    CHECK(error.find("more than 3000 ticks") != std::string::npos);
    CHECK(w.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));  // the timeline still can
  }
  c.nominal_max_offset = 0;  // the default: half a duration
  MpdWriter w(c);
  w.add_segment(0, 186000);
  w.add_segment(186000, 174000);
  std::string text, error;
  CHECK(w.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text, &error));
}

TEST(dash_presentation_time_offset_starts_the_period_at_the_first_tfdt) {
  // A recording whose media clock starts at 10 s (as Apple's HLS example does).
  MpdConfig c = video();
  c.presentation_time_offset = 900000;
  MpdWriter w(c);
  w.add_segment(900000, 180000);
  w.add_segment(1080000, 180000);
  std::string text, error;
  CHECK(w.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));
  CHECK(text.find(" presentationTimeOffset=\"900000\"") != std::string::npos);
  CHECK(text.find(" mediaPresentationDuration=\"PT4.000S\"") != std::string::npos);  // 4 s, not 14 s
  auto mpd = parse_mpd(text);
  auto list = mpd ? list_segments(mpd->periods[0].sets[0].representations[0], mpd->periods[0].duration) : std::nullopt;
  CHECK(list && list->size() == 2 && (*list)[0].start == 0.0 && (*list)[0].time == 900000);

  MpdWriter early(c);
  early.add_segment(0, 180000);  // before the offset
  CHECK(!early.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));
  CHECK(error.find("before presentationTimeOffset") != std::string::npos);
}

TEST(dash_manifests_that_cannot_be_written_are_refused) {
  std::string text, error;
  MpdWriter empty(video());
  CHECK(!empty.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));
  CHECK(error.find("needs at least one segment") != std::string::npos);
  CHECK(!empty.write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, 0, text, &error));
  CHECK(error.find("needs availabilityStartTime") != std::string::npos);

  MpdConfig c = video();
  c.availability_start_ms = 1764756930250;
  c.minimum_update_period_ms = 2000;
  const int64_t now = 1764756930250;
  MpdWriter live(c);
  CHECK(live.write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, now, text));
  CHECK(!live.write(MpdType::dynamic_presentation, SegmentTiming::timeline, now, text, &error));  // nothing to list yet
  c.nominal_duration = 0;
  MpdWriter no_duration(c);
  CHECK(!no_duration.write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, now, text, &error));
  CHECK(error.find("nominal segment duration of 0") != std::string::npos);

  c = video();
  c.codecs.clear();
  CHECK(!four_segments(c).write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));
  c = video();
  c.media.clear();
  CHECK(!four_segments(c).write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));

  // Values are escaped: a URL with '&' stays one attribute and reads back unchanged.
  c = video();
  c.media = "seg_$Number$.m4s?a=1&b=2";
  c.representation_id = "v\"1";
  CHECK(four_segments(c).write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));
  CHECK(text.find("media=\"seg_$Number$.m4s?a=1&amp;b=2\"") != std::string::npos);
  auto mpd = parse_mpd(text, &error);
  CHECK(mpd && mpd->periods[0].sets[0].representations[0].segments.media == "seg_$Number$.m4s?a=1&b=2");
  CHECK(mpd && mpd->periods[0].sets[0].representations[0].id == "v\"1");
}

// The segmenter feeding both description writers: one set of segments, two descriptions.
namespace {
struct BothSink : mp4::SegmentSink {
  MpdWriter mpd;
  hls::MediaPlaylistWriter playlist;
  std::vector<uint64_t> starts;
  BothSink(const MpdConfig& m, const hls::MediaPlaylistConfig& h) : mpd(m), playlist(h) {}
  void on_segment_start(uint64_t, uint64_t start) override { starts.push_back(start); }
  void on_bytes(const uint8_t*, size_t) override {}
  void on_segment_end(const mp4::SegmentInfo& info) override {
    mpd.add_segment(info.start, info.duration);
    playlist.add_segment("segment_" + std::to_string(info.number) + ".m4s", info.duration);
  }
};
}  // namespace

TEST(dash_and_hls_describe_the_same_segments_from_chromes_recording) {
  std::string file = test_data("chrome_6_fragments.mp4");
  const uint8_t* data = reinterpret_cast<const uint8_t*>(file.data());
  auto tracks = mp4::read_tracks(data, file.size());
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->size() != 1) return;
  const mp4::Track& t = (*tracks)[0];

  MpdConfig m = video();
  m.timescale = t.timescale;  // 30000: Chrome's own clock
  m.nominal_duration = 2 * t.timescale;
  hls::MediaPlaylistConfig h;
  h.init_uri = "video.init";
  h.timescale = t.timescale;
  h.target_duration = 2;
  h.media_sequence = 1001;
  BothSink sink(m, h);
  mp4::SegmenterConfig sc;
  sc.timescale = t.timescale;
  sc.segment_ms = 2000;
  sc.first_segment = 1001;
  mp4::Segmenter s(sc, sink);
  for (const mp4::Sample& f : t.samples) CHECK(s.push(data + f.offset, f.size, f.decode_time, f.keyframe));
  CHECK(s.finish(t.samples.back().decode_time + t.samples.back().duration));

  std::string text, error;
  CHECK(sink.mpd.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));
  auto mpd = parse_mpd(text, &error);
  auto dash_list = mpd ? list_segments(mpd->periods[0].sets[0].representations[0], mpd->periods[0].duration, &error) : std::nullopt;
  auto hls_list = hls::parse_media(sink.playlist.final());
  CHECK(dash_list && hls_list);
  if (!dash_list || !hls_list) return;
  CHECK_EQ(dash_list->size(), size_t(3));
  CHECK_EQ(hls_list->segments.size(), size_t(3));
  for (size_t i = 0; i < 3 && i < dash_list->size(); i++) {
    CHECK_EQ((*dash_list)[i].time, sink.starts[i]);  // DASH states each start exactly: = the segment's tfdt
    double tfdt = double(sink.starts[i]) / t.timescale;
    CHECK(hls_list->segments[i].start > tfdt - 0.00002 && hls_list->segments[i].start < tfdt + 0.00002);  // HLS: by the sum
    CHECK_EQ("video/" + hls_list->segments[i].uri, (*dash_list)[i].url);  // the same files
  }
}

// Found in review: with one nominal duration a player COUNTS the segments from the total
// length, and computes each one's place from its number alone.
TEST(dash_nominal_duration_must_match_the_segments) {
  std::string text, error;
  auto count_a_player_computes = [](const std::string& mpd_text) {
    auto mpd = parse_mpd(mpd_text);
    if (!mpd) return size_t(0);
    auto list = list_segments(mpd->periods[0].sets[0].representations[0], mpd->periods[0].duration);
    return list ? list->size() : size_t(0);
  };

  // 29.97 fps: three segments of 6.006 s under a nominal 6 s. The real end is 18.018 s, which
  // a player would read as ceil(18.018 / 6) = 4 segments; the total is capped at 3 × 6 s.
  MpdConfig c = video();
  c.nominal_duration = 540000;
  MpdWriter a(c);
  a.add_segment(0, 540540);
  a.add_segment(540540, 540540);
  a.add_segment(1081080, 540540);
  CHECK(a.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text, &error));
  CHECK(text.find("mediaPresentationDuration=\"PT18.000S\"") != std::string::npos);
  CHECK_EQ(count_a_player_computes(text), size_t(3));

  // Rounding alone: two segments of exactly the nominal 543003 ticks end at 12.0667 s; rounded up
  // that is 12.067 s and 3 segments. The total stays at or below 2 durations.
  c.nominal_duration = 543003;
  MpdWriter b(c);
  b.add_segment(0, 543003);
  b.add_segment(543003, 543003);
  CHECK(b.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text));
  CHECK_EQ(count_a_player_computes(text), size_t(2));
  CHECK(b.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text));  // a timeline lists them: rounding up is right there
  CHECK(text.find("mediaPresentationDuration=\"PT12.067S\"") != std::string::npos);
  CHECK_EQ(count_a_player_computes(text), size_t(2));

  // A short last segment still counts: 2 × 2 s + 0.5 s → the total lands in the third slot.
  c.nominal_duration = 180000;
  MpdWriter d(c);
  d.add_segment(0, 180000);
  d.add_segment(180000, 180000);
  d.add_segment(360000, 45000);
  CHECK(d.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text));
  CHECK_EQ(count_a_player_computes(text), size_t(3));

  // Segments of 3 s under a nominal 2 s: segment 3 starts at 6 s, a whole duration from its slot
  // at 4 s. A player would fetch the wrong piece, so the nominal form is refused.
  MpdWriter e(c);
  e.add_segment(0, 270000);
  e.add_segment(270000, 270000);
  e.add_segment(540000, 270000);
  CHECK(!e.write(MpdType::static_presentation, SegmentTiming::nominal_duration, 0, text, &error));
  CHECK(error.find("segment 1003 starts 180000 ticks from its nominal place") != std::string::npos);
  CHECK(e.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text));  // the timeline has no such limit
  CHECK_EQ(count_a_player_computes(text), size_t(3));
}

TEST(dash_epoch_timeline_anchors_a_live_mpd_at_1970) {
  // Step C1.15c. Media time 0 is 1970-01-01 (DASH-IF Ingest §6.2): segment N of 2 s starts at
  // N × 2 s. A recording that starts on 2025-12-06 at 05:46:40 UTC (1765000000 s) begins with
  // segment 882500000.
  MpdConfig c = video();
  c.epoch_timeline = true;
  c.start_number = 882500000;
  c.presentation_time_offset = 158850000000000;  // 1765000000 s at 90 kHz: the first tfdt
  c.minimum_update_period_ms = 2000;
  MpdWriter w(c);
  std::string text, error;

  // Live, one nominal duration: a player computes N from the clock alone.
  CHECK(w.write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, 1765000000000, text, &error));
  CHECK_EQ(error, "");
  CHECK(text.find(" availabilityStartTime=\"1970-01-01T00:00:00.000Z\"") != std::string::npos);
  CHECK(text.find("<Period id=\"0\" start=\"PT0S\">") != std::string::npos);
  CHECK(text.find(" startNumber=\"0\" duration=\"180000\"/>") != std::string::npos);
  CHECK(text.find("presentationTimeOffset") == std::string::npos);  // 0

  // Live, a timeline: it lists the segments that exist, from the first one's number.
  w.add_segment(158850000000000, 180000);
  w.add_segment(158850000180000, 180000);
  CHECK(w.write(MpdType::dynamic_presentation, SegmentTiming::timeline, 1765000004000, text, &error));
  CHECK(text.find(" startNumber=\"882500000\">") != std::string::npos);
  CHECK(text.find("<S t=\"158850000000000\" d=\"180000\" r=\"1\"/>") != std::string::npos);
  auto mpd = parse_mpd(text, &error);
  auto list = mpd ? list_segments(mpd->periods[0].sets[0].representations[0], 0, &error) : std::nullopt;
  CHECK(list && list->size() == 2 && (*list)[1].url == "video/segment_882500001.m4s");
  // The nominal places agree: segment 882500001 at 882500001 × 2 s.
  CHECK(w.write(MpdType::dynamic_presentation, SegmentTiming::nominal_duration, 1765000004000, text, &error));

  // Static: the Period starts at the first segment, as without the epoch — not 56 years of nothing.
  CHECK(w.write(MpdType::static_presentation, SegmentTiming::timeline, 0, text, &error));
  CHECK(text.find("mediaPresentationDuration=\"PT4.000S\"") != std::string::npos);
  CHECK(text.find("presentationTimeOffset=\"158850000000000\"") != std::string::npos);
  CHECK(text.find("availabilityStartTime") == std::string::npos);
}
