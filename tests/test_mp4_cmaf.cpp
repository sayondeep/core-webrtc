// Step C1.5 — the CMAF rules (src/mp4/cmaf.h), on hand-made files that break
// one rule each, and on two real streams.
//
// tests/data/dash_bbb_init.mp4, dash_bbb_seg_1.m4s: header and first segment
// (4 s) of a public DASH test stream of "Big Buck Bunny" (© Blender Foundation,
// CC BY 3.0), dash.akamaized.net/akamai/bbb_30fps/bbb_30fps_320x180_200k/.

#include <string>
#include <vector>

#include "mp4/cmaf.h"
#include "mp4/sample_table.h"
#include "mp4_build.h"
#include "test.h"
#include "test_data.h"

// A fragment of two frames, 40 ticks each (from trex): an IDR and a P slice,
// each one NAL unit of 1 byte behind its 4-byte length.
static Frag frag(uint32_t sequence, uint64_t start) {
  Frag f;
  f.sequence = sequence;
  f.start = start;
  f.trun_flags = kTrunDataOffset | kTrunFirstSampleFlags | kTrunSize;
  f.count = 2;
  f.first_flags = u32s({kIFrame});
  f.rows = u32s({5, 5});
  f.media = from_hex("00000001 65  00000001 41");
  return f;
}
static Bytes cmaf_ftyp() { return brands_box("ftyp", {"cmfc", "iso6", "cmfc"}); }

// The ids of the rules a file breaks, e.g. "brand continuous".
static std::string broken(const Bytes& file, CmafReport* out = nullptr) {
  std::string error;
  auto report = check_cmaf(file.data(), file.size(), &error);
  if (!report) return "UNREADABLE: " + error;
  std::string ids;
  for (const CmafFinding& f : report->findings)
    if (f.verdict == Verdict::fail) ids += (ids.empty() ? "" : " ") + std::string(f.id);
  if (out) *out = *report;
  return ids;
}

TEST(cmaf_header_and_fragments_that_follow_the_rules_pass) {
  CmafReport report;
  CHECK_EQ(broken(cat({cmaf_ftyp(), init(), frag(1, 0).build(), frag(2, 80).build()}), &report), "");
  CHECK_EQ(report.fragments, size_t(2));
  CHECK_EQ(report.chunks, size_t(0));
  // A header alone is a valid input too: the init segment, before any media.
  CHECK_EQ(broken(cat({cmaf_ftyp(), init()})), "");
  // styp in front of a segment is allowed.
  CHECK_EQ(broken(cat({cmaf_ftyp(), init(), brands_box("styp", {"msdh", "msdh"}), frag(1, 0).build()})), "");
}

TEST(cmaf_each_broken_rule_is_named) {
  Bytes head = cat({cmaf_ftyp(), init()});

  // No CMAF brand: structurally fine, but it does not say so.
  CHECK_EQ(broken(cat({brands_box("ftyp", {"isom", "isom", "iso6"}), init(), frag(1, 0).build()})), "brand");

  // Video and audio in one file: a CMAF track is ONE track.
  CHECK_EQ(broken(cat({cmaf_ftyp(), init(true, 2), frag(1, 0).build()})), "one-track");

  Frag f = frag(1, 0);  // no tfdt: the piece does not know where it belongs
  f.tfdt = false;
  CHECK_EQ(broken(cat({head, f.build()})), "tfdt");

  f = frag(1, 0);  // offsets not declared as counted from the moof
  f.tfhd_flags = 0;
  CHECK_EQ(broken(cat({head, f.build()})), "base-is-moof");

  f = frag(1, 0);  // two trun boxes in one traf
  f.second_run = true;
  CHECK_EQ(broken(cat({head, f.build()})), "one-trun");

  f = frag(1, 0);  // 4 bytes in the mdat that no frame uses
  f.media = from_hex("00000001 65  00000001 41  deadbeef");
  CHECK_EQ(broken(cat({head, f.build()})), "mdat");

  f = frag(1, 0);  // the stream starts with a P frame: nothing can be decoded
  f.first_flags = u32s({kPFrame});
  CHECK_EQ(broken(cat({head, f.build()})), "keyframe");

  f = frag(1, 0);  // a frame that lasts no time
  f.trun_flags |= kTrunDuration;
  f.rows = u32s({40, 5, 0, 5});
  CHECK_EQ(broken(cat({head, f.build()})), "durations");

  f = frag(1, 0);  // a NAL length that runs past the frame
  f.media = from_hex("00000009 65  00000001 41");
  CHECK_EQ(broken(cat({head, f.build()})), "nal-lengths");
}

TEST(cmaf_decode_times_must_continue_exactly) {
  Bytes head = cat({cmaf_ftyp(), init()});
  CmafReport report;
  // The first fragment ends at 80. One tick late is a gap, one tick early an overlap.
  CHECK_EQ(broken(cat({head, frag(1, 0).build(), frag(2, 81).build()}), &report), "continuous");
  CHECK(report.find("continuous")->detail.find("a gap of 1 ticks") != std::string::npos);
  CHECK_EQ(broken(cat({head, frag(1, 0).build(), frag(2, 79).build()}), &report), "continuous");
  CHECK(report.find("continuous")->detail.find("an overlap of 1 ticks") != std::string::npos);
  // A stream may START anywhere: only the steps between fragments count.
  CHECK_EQ(broken(cat({head, frag(7, 5000).build(), frag(8, 5080).build()})), "");
}

TEST(cmaf_a_moof_without_keyframe_is_a_chunk_of_the_fragment_before) {
  Bytes head = cat({cmaf_ftyp(), init()});
  Frag chunk = frag(2, 80);
  chunk.first_flags = u32s({kPFrame});  // continues the fragment: low-latency delivery
  CmafReport report;
  CHECK_EQ(broken(cat({head, frag(1, 0).build(), chunk.build(), frag(3, 160).build()}), &report), "");
  CHECK_EQ(report.fragments, size_t(2));
  CHECK_EQ(report.chunks, size_t(1));
}

TEST(cmaf_chrome_recording_breaks_two_rules) {
  std::string file = test_data("chrome_6_fragments.mp4");
  Bytes bytes(file.begin(), file.end());
  CmafReport report;
  // Not declared as CMAF, and each tfdt a fraction of a millisecond late.
  CHECK_EQ(broken(bytes, &report), "brand continuous");
  CHECK_EQ(report.fragments, size_t(6));
  const CmafFinding* c = report.find("continuous");
  CHECK(c && c->detail.find("5 of 5") != std::string::npos);
}

TEST(cmaf_public_dash_stream_follows_the_structure_without_the_brand) {
  std::string file = test_data("dash_bbb_init.mp4") + test_data("dash_bbb_seg_1.m4s");  // glued: a valid MP4
  Bytes bytes(file.begin(), file.end());
  CHECK_EQ(bytes.size(), size_t(705 + 92461));
  CmafReport report;
  // 'iso5 dash msix avc1': made for DASH before CMAF brands were common. And (C1.25c) its sidx is
  // wrong: referenced_size 90869 is its mdat ALONE — ISO 14496-12 counts the subsegment's moof too
  // (1524 bytes here). Players get away with it (they take segment bounds from the manifest); a
  // server that reads a segment's size or duration from its index would not.
  CHECK_EQ(broken(bytes, &report), "brand sidx");
  CHECK_EQ(report.fragments, size_t(1));
  const CmafFinding* styp = report.find("styp");
  CHECK(styp && styp->detail.find("msdh") != std::string::npos);
  const CmafFinding* index = report.find("sidx");
  CHECK(index && index->detail.find("bytes 773-91642 are not whole boxes") != std::string::npos);  // 773 + 90869
  CHECK(report.find("other-boxes") == nullptr);  // sidx is a known box now

  // High profile, yet no B-frames in this encode: its trun (flags 0x701) has
  // duration, size and flags per frame, but no display-offset column.
  auto tracks = read_tracks(bytes.data(), bytes.size());
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->empty()) return;
  const Track& t = (*tracks)[0];
  CHECK_EQ(codec_string(*t.avc), "avc1.64000D");
  CHECK_EQ(t.samples.size(), size_t(120));  // 4 s at 30 fps in one segment
  bool reordered = false;
  for (const Sample& s : t.samples)
    if (s.display_offset != 0) reordered = true;
  CHECK(!reordered);
  CHECK(t.samples[0].keyframe && !t.samples[1].keyframe);
}
