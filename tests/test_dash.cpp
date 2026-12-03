// Step C1.7 — DASH manifests: the small XML reader (src/dash/xml.h) and the
// MPD with its segment templates (src/dash/mpd.h). The manifests are written
// by hand, in the shape of a public stream (Akamai's Big Buck Bunny: fixed
// segment duration) and of a Push AV recording (SegmentTimeline).

#include <string>

#include "dash/mpd.h"
#include "dash/xml.h"
#include "test.h"

using namespace wr;
using namespace wr::dash;

// ---------------------------------------------------------------------------
// XML
// ---------------------------------------------------------------------------
TEST(xml_elements_attributes_and_text) {
  std::string error;
  auto root = parse_xml(
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!-- a manifest -->\n"
      "<MPD type=\"static\" xmlns:xsi='http://www.w3.org/2001/XMLSchema-instance'>\n"
      "  <BaseURL> ./media/ </BaseURL>\n"
      "  <Period id=\"p0\">\n"
      "    <!-- one version -->\n"
      "    <Representation id=\"v1\" width=\"320\"/>\n"
      "    <Representation id=\"v2\" width=\"640\"></Representation>\n"
      "  </Period>\n"
      "</MPD>\n",
      &error);
  CHECK_EQ(error, "");
  if (!root) return;
  CHECK_EQ(root->name, "MPD");
  CHECK_EQ(*root->attribute("type"), "static");
  CHECK_EQ(*root->attribute("xmlns:xsi"), "http://www.w3.org/2001/XMLSchema-instance");  // single quotes
  CHECK(root->attribute("id") == nullptr);
  CHECK_EQ(root->child("BaseURL")->text, "./media/");  // trimmed
  const XmlElement* period = root->child("Period");
  CHECK(period && period->children.size() == 2);  // the comment is not a child
  if (!period || period->children.size() != 2) return;
  CHECK_EQ(*period->children[1].attribute("width"), "640");
}

TEST(xml_entities_become_characters) {
  auto root = parse_xml("<a href=\"seg.m4s?x=1&amp;y=2\" t=\"&lt;&gt;&quot;&apos;&#38;&#x26;\">Tom &amp; Jerry</a>");
  CHECK(root.has_value());
  if (!root) return;
  CHECK_EQ(*root->attribute("href"), "seg.m4s?x=1&y=2");  // a URL with '&' must be written &amp; in XML
  CHECK_EQ(*root->attribute("t"), "<>\"'&&");
  CHECK_EQ(root->text, "Tom & Jerry");
}

TEST(xml_that_is_not_well_formed_is_rejected) {
  auto why = [](const char* text) {
    std::string error;
    return parse_xml(text, &error) ? std::string("accepted") : error;
  };
  CHECK_EQ(why("<MPD><Period></MPD>"), "line 1: </MPD> closes <Period>");
  CHECK_EQ(why("<MPD>\n<Period>\n"), "line 2: element <Period> never closed");
  CHECK_EQ(why("<MPD type=static/>"), "line 1: attribute values are quoted");
  CHECK_EQ(why("<MPD type=\"a\" type=\"b\"/>"), "line 1: attribute type twice");
  CHECK_EQ(why("<MPD/><MPD/>"), "line 1: something after the root element");
  CHECK_EQ(why("<MPD a=\"&nbsp;\"/>"), "line 1: unknown entity &nbsp;");
  CHECK_EQ(why("just text"), "line 1: '<' was expected");
  // Refused on purpose: where XML parsers are attacked (entity expansion, external files).
  CHECK_EQ(why("<!DOCTYPE MPD [<!ENTITY a \"aaaa\">]>\n<MPD/>"), "line 1: <!DOCTYPE> is not accepted");
  CHECK_EQ(why("<MPD><![CDATA[x]]></MPD>"), "line 1: CDATA is not accepted");
  // 40 levels deep: over the limit of 32.
  std::string deep;
  for (int i = 0; i < 40; i++) deep += "<a>";
  for (int i = 0; i < 40; i++) deep += "</a>";
  CHECK_EQ(why(deep.c_str()), "line 1: elements nested too deep");
}

// ---------------------------------------------------------------------------
// Durations and templates
// ---------------------------------------------------------------------------
TEST(dash_durations_are_iso_8601) {
  CHECK(*parse_duration("PT634.566S") == 634.566);
  CHECK(*parse_duration("PT2.00S") == 2.0);
  CHECK(*parse_duration("PT1H2M3S") == 3723.0);
  CHECK(*parse_duration("P1DT12H") == 129600.0);
  CHECK(*parse_duration("PT0S") == 0.0);
  CHECK(!parse_duration("634.566"));  // no P
  CHECK(!parse_duration("PT"));       // no value
  CHECK(!parse_duration("P1M"));      // a month has no fixed length
  CHECK(!parse_duration("PT5"));      // no unit
  CHECK(!parse_duration("PT1S2H"));   // the order is fixed: hours, minutes, seconds
  CHECK(!parse_duration("PT1H1H"));   // and each unit appears once
}

// A copy of the result (CHECK_EQ must not hold a reference into a temporary).
static std::string expand(const std::string& pattern, const Representation& r, uint64_t number, uint64_t time) {
  auto s = expand_template(pattern, r, number, time);
  return s ? *s : "ERROR";
}

TEST(dash_template_identifiers_are_replaced) {
  Representation r;
  r.id = "bbb_30fps_320x180_200k";
  r.bandwidth = 254320;
  std::string error;
  CHECK_EQ(expand("$RepresentationID$/$RepresentationID$_$Number$.m4v", r, 7, 0),
           "bbb_30fps_320x180_200k/bbb_30fps_320x180_200k_7.m4v");
  CHECK_EQ(expand("segment_$Number%05d$.m4s", r, 42, 0), "segment_00042.m4s");  // zero-padded
  CHECK_EQ(expand("v_$Bandwidth$/t$Time$.m4s", r, 0, 360180), "v_254320/t360180.m4s");
  CHECK_EQ(expand("cost$$_$Number$", r, 3, 0), "cost$_3");  // $$ is one dollar sign
  CHECK_EQ(expand("track.init", r, 0, 0), "track.init");   // nothing to replace

  CHECK(!expand_template("seg_$Numbr$.m4s", r, 1, 0, &error));
  CHECK_EQ(error, "template: unknown identifier $Numbr$");
  CHECK(!expand_template("seg_$Number.m4s", r, 1, 0, &error));
  CHECK_EQ(error, "template: '$' without a closing '$'");
  CHECK(!expand_template("seg_$Number%5x$.m4s", r, 1, 0, &error));
}

// ---------------------------------------------------------------------------
// A finished stream with one fixed segment duration (the public stream's shape)
// ---------------------------------------------------------------------------
static const char* kFixed =
    "<MPD mediaPresentationDuration=\"PT634.566S\" minBufferTime=\"PT2.00S\" type=\"static\" xmlns=\"urn:mpeg:dash:schema:mpd:2011\">\n"
    " <BaseURL>./</BaseURL>\n"
    " <Period>\n"
    "  <AdaptationSet mimeType=\"video/mp4\" contentType=\"video\" subsegmentStartsWithSAP=\"1\">\n"
    "   <SegmentTemplate duration=\"120\" timescale=\"30\" media=\"$RepresentationID$/$RepresentationID$_$Number$.m4v\""
    " startNumber=\"1\" initialization=\"$RepresentationID$/$RepresentationID$_0.m4v\"/>\n"
    "   <Representation id=\"bbb_1920x1080\" codecs=\"avc1.640028\" bandwidth=\"9914554\" width=\"1920\" height=\"1080\"/>\n"
    "   <Representation id=\"bbb_320x180\" codecs=\"avc1.64000d\" bandwidth=\"254320\" width=\"320\" height=\"180\"/>\n"
    "  </AdaptationSet>\n"
    "  <AdaptationSet mimeType=\"audio/mp4\" contentType=\"audio\">\n"
    "   <SegmentTemplate duration=\"192512\" timescale=\"48000\" media=\"$RepresentationID$/$RepresentationID$_$Number$.m4a\""
    " startNumber=\"1\" initialization=\"$RepresentationID$/$RepresentationID$_0.m4a\"/>\n"
    "   <Representation id=\"bbb_a64k\" codecs=\"mp4a.40.5\" bandwidth=\"67071\" audioSamplingRate=\"48000\"/>\n"
    "  </AdaptationSet>\n"
    " </Period>\n"
    "</MPD>\n";

TEST(dash_manifest_has_periods_sets_and_representations) {
  std::string error;
  auto mpd = parse_mpd(kFixed, &error);
  CHECK_EQ(error, "");
  if (!mpd) return;
  CHECK(!mpd->dynamic);
  CHECK(mpd->duration == 634.566);
  CHECK(mpd->min_buffer_time == 2.0);
  CHECK_EQ(mpd->base_url, "./");
  CHECK_EQ(mpd->periods.size(), size_t(1));
  if (mpd->periods.size() != 1) return;
  const Period& p = mpd->periods[0];
  CHECK(p.duration == 634.566);  // one Period: as long as the presentation
  CHECK_EQ(p.sets.size(), size_t(2));
  if (p.sets.size() != 2) return;

  const AdaptationSet& video = p.sets[0];
  CHECK_EQ(video.content_type, "video");
  CHECK(video.starts_with_keyframe);
  CHECK_EQ(video.representations.size(), size_t(2));
  if (video.representations.size() != 2) return;
  const Representation& low = video.representations[1];
  CHECK_EQ(low.mime_type, "video/mp4");  // inherited from the AdaptationSet
  CHECK_EQ(low.codecs, "avc1.64000d");   // mimeType + codecs = the string for addSourceBuffer
  CHECK_EQ(low.bandwidth, 254320u);
  CHECK_EQ(low.width, 320u);
  CHECK_EQ(low.segments.duration, uint64_t(120));  // the set's template, inherited too
  CHECK_EQ(low.segments.timescale, uint64_t(30));

  CHECK_EQ(p.sets[1].content_type, "audio");
  CHECK_EQ(p.sets[1].representations[0].segments.timescale, uint64_t(48000));
}

TEST(dash_fixed_duration_template_gives_urls_and_times) {
  auto mpd = parse_mpd(kFixed);
  CHECK(mpd.has_value());
  if (!mpd) return;
  const Period& p = mpd->periods[0];
  const Representation& low = p.sets[0].representations[1];
  std::string error;
  auto segments = list_segments(low, p.duration, &error);
  CHECK_EQ(error, "");
  if (!segments) return;
  // 120 / 30 = 4 s each; 634.566 / 4 = 158.6 -> 159 segments (checked against the server: 159 exists, 160 is a 404).
  CHECK_EQ(segments->size(), size_t(159));
  if (segments->size() != 159) return;
  CHECK_EQ((*segments)[0].url, "bbb_320x180/bbb_320x180_1.m4v");
  CHECK_EQ((*segments)[0].number, uint64_t(1));
  CHECK((*segments)[0].start == 0.0 && (*segments)[0].duration == 4.0);
  CHECK_EQ((*segments)[1].time, uint64_t(120));  // what segment 2's tfdt holds, in the template's timescale
  CHECK((*segments)[1].start == 4.0);
  const SegmentRef& last = segments->back();
  CHECK_EQ(last.url, "bbb_320x180/bbb_320x180_159.m4v");
  CHECK(last.start == 632.0);
  CHECK(last.duration > 2.565 && last.duration < 2.567);  // what is left of the 634.566 s

  CHECK_EQ(expand(low.segments.initialization, low, 0, 0), "bbb_320x180/bbb_320x180_0.m4v");

  // Audio: 192512 / 48000 = 4.0107 s — 188 AAC frames of 1024 samples. Not the video's 4 s.
  auto audio = list_segments(p.sets[1].representations[0], p.duration);
  CHECK(audio && audio->size() == 159);
  if (audio) CHECK((*audio)[1].start > 4.0106 && (*audio)[1].start < 4.0108);

  // Without the Period's length a fixed duration cannot say where the list ends.
  CHECK(!list_segments(low, 0, &error));
  CHECK(error.find("needs the Period's duration") != std::string::npos);
}

// ---------------------------------------------------------------------------
// SegmentTimeline: real durations — what a camera needs
// ---------------------------------------------------------------------------
static std::string timeline_mpd(const char* entries, const char* extra = "") {
  return std::string("<MPD type=\"static\" mediaPresentationDuration=\"PT16S\">\n"
                     " <Period>\n"
                     "  <AdaptationSet mimeType=\"video/mp4\" startWithSAP=\"1\">\n"
                     "   <Representation id=\"video\" codecs=\"avc1.42C01F\" bandwidth=\"4000000\" width=\"1920\" height=\"1080\">\n"
                     "    <SegmentTemplate timescale=\"90000\" media=\"segment_$Number$.m4s\" startNumber=\"1001\" initialization=\"video.init\" ") +
         extra + ">\n     <SegmentTimeline>\n" + entries + "     </SegmentTimeline>\n    </SegmentTemplate>\n"
                                                           "   </Representation>\n  </AdaptationSet>\n </Period>\n</MPD>\n";
}

TEST(dash_segment_timeline_lists_real_durations) {
  // Three segments of 4.002 s, then one of 3.996 s: keyframe to keyframe, as captured.
  std::string error;
  auto mpd = parse_mpd(timeline_mpd("      <S t=\"0\" d=\"360180\" r=\"2\"/>\n      <S d=\"359640\"/>\n"), &error);
  CHECK_EQ(error, "");
  if (!mpd) return;
  const Representation& r = mpd->periods[0].sets[0].representations[0];
  CHECK_EQ(mpd->periods[0].sets[0].content_type, "video");  // from mimeType "video/mp4"
  CHECK_EQ(r.segments.timeline.size(), size_t(2));
  auto segments = list_segments(r, mpd->periods[0].duration, &error);
  CHECK_EQ(error, "");
  if (!segments) return;
  CHECK_EQ(segments->size(), size_t(4));  // r="2" means two MORE: three in all
  if (segments->size() != 4) return;
  CHECK_EQ((*segments)[0].url, "segment_1001.m4s");
  CHECK_EQ((*segments)[3].url, "segment_1004.m4s");
  CHECK_EQ((*segments)[2].time, uint64_t(720360));
  CHECK_EQ((*segments)[3].time, uint64_t(1080540));  // no t: starts where the third ended
  CHECK((*segments)[1].start == 4.002);
  CHECK((*segments)[3].duration == 3.996);
}

TEST(dash_segment_timeline_gaps_offsets_and_open_ends) {
  std::string error;
  // A lost segment: the next <S> has its own t, later than where the last one ended.
  auto mpd = parse_mpd(timeline_mpd("      <S t=\"0\" d=\"360000\"/>\n      <S t=\"720000\" d=\"360000\"/>\n"));
  auto segments = list_segments(mpd->periods[0].sets[0].representations[0], 16, &error);
  CHECK(segments && segments->size() == 2);
  if (segments && segments->size() == 2) {
    CHECK((*segments)[1].start == 8.0);  // 4–8 s is a hole, and the manifest says so
    CHECK_EQ((*segments)[1].url, "segment_1002.m4s");  // numbers do not skip, times do
  }

  // r="-1": repeat to the end of the Period (16 s / 4 s = 4 segments).
  mpd = parse_mpd(timeline_mpd("      <S t=\"0\" d=\"360000\" r=\"-1\"/>\n"));
  segments = list_segments(mpd->periods[0].sets[0].representations[0], 16, &error);
  CHECK(segments && segments->size() == 4);

  // presentationTimeOffset: the media's clock starts at 10 s (as in Apple's HLS stream); the Period at 0.
  mpd = parse_mpd(timeline_mpd("      <S t=\"900000\" d=\"360000\" r=\"1\"/>\n", "presentationTimeOffset=\"900000\""));
  segments = list_segments(mpd->periods[0].sets[0].representations[0], 16, &error);
  CHECK(segments && segments->size() == 2);
  if (segments && segments->size() == 2) {
    CHECK_EQ((*segments)[0].time, uint64_t(900000));  // $Time$ and tfdt keep the media's clock
    CHECK((*segments)[0].start == 0.0);               // the player's timeline starts at 0
    CHECK((*segments)[1].start == 4.0);
  }

  // Segments may not overlap, and a count from the manifest is not trusted.
  mpd = parse_mpd(timeline_mpd("      <S t=\"0\" d=\"360000\"/>\n      <S t=\"100\" d=\"360000\"/>\n"));
  CHECK(!list_segments(mpd->periods[0].sets[0].representations[0], 16, &error));
  CHECK(error.find("starts before the previous segment ends") != std::string::npos);
  CHECK(!parse_mpd(timeline_mpd("      <S t=\"0\" d=\"1\" r=\"4000000000\"/>\n"), &error));
  CHECK(error.find("bad repeat count") != std::string::npos);
  CHECK(!parse_mpd(timeline_mpd("      <S t=\"0\"/>\n"), &error));
  CHECK(error.find("needs a duration d") != std::string::npos);
}

TEST(dash_manifests_that_cannot_be_used_are_rejected) {
  auto why = [](const char* text) {
    std::string error;
    return parse_mpd(text, &error) ? std::string("accepted") : error;
  };
  CHECK_EQ(why("<Playlist/>"), "the root element is <Playlist>, not <MPD>");
  CHECK_EQ(why("<MPD type=\"static\"/>"), "an MPD needs at least one Period");
  CHECK_EQ(why("<MPD type=\"live\"><Period/></MPD>"), "MPD type is static or dynamic");
  CHECK_EQ(why("<MPD mediaPresentationDuration=\"634\"><Period/></MPD>"),
           "mediaPresentationDuration=\"634\" is not a duration (PT...S)");
  CHECK_EQ(why("<MPD><Period><AdaptationSet><Representation id=\"v\"/></AdaptationSet></Period></MPD>"),
           "Representation v needs bandwidth");
  CHECK_EQ(why("<MPD><Period><AdaptationSet><SegmentTemplate timescale=\"0\"/></AdaptationSet></Period></MPD>"),
           "SegmentTemplate: timescale 0");
  CHECK_EQ(why("<MPD><Period></MPD>"), "line 1: </MPD> closes <Period>");  // XML errors come through

  // A live manifest parses; a Representation without a template cannot be listed.
  std::string error;
  auto mpd = parse_mpd("<MPD type=\"dynamic\"><Period><AdaptationSet mimeType=\"video/mp4\">"
                       "<Representation id=\"v\" bandwidth=\"1\"/></AdaptationSet></Period></MPD>");
  CHECK(mpd && mpd->dynamic);
  if (mpd) CHECK(!list_segments(mpd->periods[0].sets[0].representations[0], 0, &error));
  CHECK(error.find("no SegmentTemplate") != std::string::npos);
}

// Fix in C1.12: the reader looked for "segmentStartsWithSAP", which DASH does not have.
TEST(dash_start_with_sap_is_the_segment_attribute) {
  auto set_of = [](const char* attribute) {
    std::string text = std::string("<MPD><Period><AdaptationSet mimeType=\"video/mp4\" ") + attribute +
                       "><Representation id=\"v\" bandwidth=\"1\"/></AdaptationSet></Period></MPD>";
    auto mpd = parse_mpd(text);
    return mpd && mpd->periods[0].sets[0].starts_with_keyframe;
  };
  CHECK(set_of("startWithSAP=\"1\""));             // segments start with a keyframe
  CHECK(set_of("startWithSAP=\"2\""));             // ... one that B-frames are shown before
  CHECK(set_of("subsegmentStartsWithSAP=\"1\""));  // the on-demand form (Akamai's manifest)
  CHECK(!set_of("startWithSAP=\"0\""));            // no promise
  CHECK(!set_of("segmentStartsWithSAP=\"1\""));    // not a DASH attribute: ignored, as dash.js ignores it
}

// Found in review: startWithSAP may sit on each Representation, and it wins over the
// sub-segment attribute when both are present.
TEST(dash_start_with_sap_on_representations_and_its_precedence) {
  auto set_of = [](const char* set_attributes, const char* representations) {
    std::string text = std::string("<MPD><Period><AdaptationSet mimeType=\"video/mp4\" ") + set_attributes + ">" +
                       representations + "</AdaptationSet></Period></MPD>";
    auto mpd = parse_mpd(text);
    return mpd && mpd->periods[0].sets[0].starts_with_keyframe;
  };
  const char* one = "<Representation id=\"a\" bandwidth=\"1\"/>";
  CHECK(set_of("", "<Representation id=\"a\" bandwidth=\"1\" startWithSAP=\"1\"/>"
                   "<Representation id=\"b\" bandwidth=\"2\" startWithSAP=\"2\"/>"));     // on every Representation
  CHECK(!set_of("", "<Representation id=\"a\" bandwidth=\"1\" startWithSAP=\"1\"/>"
                    "<Representation id=\"b\" bandwidth=\"2\"/>"));                          // not on all of them
  CHECK(set_of("startWithSAP=\"1\" subsegmentStartsWithSAP=\"0\"", one));  // the segment attribute wins
  CHECK(!set_of("startWithSAP=\"0\" subsegmentStartsWithSAP=\"1\"", one));
}
