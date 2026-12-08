// Step C1.10 — segments and chunks (src/mp4/segmenter.h). The frames here are
// made up and the clock is ours, so every boundary can be stated exactly.

#include <algorithm>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "mp4/avc.h"
#include "mp4/box.h"
#include "mp4/cmaf.h"
#include "mp4/init_segment.h"
#include "mp4/sample_table.h"
#include "mp4/segmenter.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::mp4;

namespace {

// Keeps every segment, and notes how many bytes had arrived at each moment.
struct Collector : SegmentSink {
  struct Segment {
    SegmentInfo info;
    Bytes bytes;
  };
  std::vector<Segment> segments;
  std::string events;      // "S" segment start, "b" bytes, "E" segment end
  size_t bytes_so_far = 0;

  void on_segment_start(uint64_t number, uint64_t start) override {
    segments.emplace_back();
    segments.back().info.number = number;
    segments.back().info.start = start;
    events += "S";
  }
  void on_bytes(const uint8_t* data, size_t size) override {
    segments.back().bytes.insert(segments.back().bytes.end(), data, data + size);
    bytes_so_far += size;
    if (events.empty() || events.back() != 'b') events += "b";
  }
  void on_segment_end(const SegmentInfo& info) override {
    segments.back().info = info;
    events += "E";
  }

  Bytes all() const {
    Bytes out;
    for (const Segment& s : segments) out.insert(out.end(), s.bytes.begin(), s.bytes.end());
    return out;
  }
};

VideoTrackConfig track() {
  VideoTrackConfig c;  // 1280x720, from the SPS (C1.15a)
  c.sps = from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724");
  c.pps = from_hex("68ce3c80");
  return c;
}

// A camera: `fps_ticks` ticks between frames, a keyframe every `gop` frames.
// Keyframes are 200 bytes, the others 20 (one NAL unit each).
struct Camera {
  uint64_t frame_ticks = 3000;  // 30 fps at 90000
  uint32_t gop = 30;
  uint64_t time = 0;
  uint32_t count = 0;

  bool run(Segmenter& s, uint32_t frames, std::string* error = nullptr) {
    for (uint32_t i = 0; i < frames; i++, count++, time += frame_ticks) {
      bool key = count % gop == 0;
      Bytes sample = {0, 0, 0, 0, uint8_t(key ? 0x65 : 0x41)};
      sample.resize(key ? 200 : 20, 0x80);
      sample[3] = uint8_t(sample.size() - 4);
      if (!s.push(sample.data(), sample.size(), time, key, error)) return false;
    }
    return true;
  }
};

// The init segment followed by everything the sink got: must be one valid CMAF track.
std::string cmaf_failures(const Collector& sink, CmafReport* out = nullptr) {
  Bytes file;
  write_init_segment(track(), file);
  Bytes media = sink.all();
  file.insert(file.end(), media.begin(), media.end());
  std::string error;
  auto report = check_cmaf(file.data(), file.size(), &error);
  if (!report) return "UNREADABLE: " + error;
  std::string ids;
  for (const CmafFinding& f : report->findings)
    if (f.verdict == Verdict::fail) ids += (ids.empty() ? "" : " ") + std::string(f.id);
  if (out) *out = *report;
  return ids;
}

}  // namespace

TEST(segmenter_cuts_at_the_keyframe_when_the_segment_is_due) {
  // 30 fps, a keyframe every second, 4 s segments, 10 s recorded.
  Collector sink;
  SegmenterConfig c;
  Segmenter s(c, sink);
  Camera camera;
  std::string error;
  CHECK(camera.run(s, 300, &error));
  CHECK(s.finish(camera.time, &error));
  CHECK_EQ(error, "");

  CHECK_EQ(sink.segments.size(), size_t(3));
  if (sink.segments.size() != 3) return;
  const uint64_t starts[] = {0, 360000, 720000};       // 0 s, 4 s, 8 s
  const uint64_t durations[] = {360000, 360000, 180000};  // 4 s, 4 s, and the 2 s that were left
  const uint32_t frames[] = {120, 120, 60};
  for (size_t i = 0; i < 3; i++) {
    const SegmentInfo& info = sink.segments[i].info;
    CHECK_EQ(info.number, uint64_t(1 + i));     // numbered from 1 by default (Matter's layer sets 1001)
    CHECK_EQ(info.start, starts[i]);
    CHECK_EQ(info.duration, durations[i]);
    CHECK_EQ(info.frames, frames[i]);
    CHECK_EQ(info.chunks, 1u);                  // no ChunkDuration: one moof + mdat
    CHECK_EQ(info.bytes, sink.segments[i].bytes.size());
    // Every segment file starts with styp.
    CHECK_EQ(to_hex(sink.segments[i].bytes.data() + 4, 4), "73747970");
  }
  CHECK_EQ(sink.events, "SbESbESbE");

  CmafReport report;
  CHECK_EQ(cmaf_failures(sink, &report), "");
  CHECK_EQ(report.fragments, size_t(3));
  CHECK(report.find("styp")->detail.find("3 styp") != std::string::npos);
}

TEST(segmenter_chunks_let_bytes_out_before_the_segment_ends) {
  SegmenterConfig c;
  c.chunk_ms = 1000;
  Camera plain_camera, chunked_camera;
  Collector plain_sink, chunked_sink;
  SegmenterConfig no_chunks;
  Segmenter plain(no_chunks, plain_sink), chunked(c, chunked_sink);

  // 1.5 s into the recording: without chunks nothing has left; with 1 s chunks the first second has.
  CHECK(plain_camera.run(plain, 45) && chunked_camera.run(chunked, 45));
  CHECK_EQ(plain_sink.bytes_so_far, size_t(0));  // nothing: since C1.18b even the styp waits for the first moof
  CHECK(chunked_sink.bytes_so_far > 24 + 200 + 29 * 20);  // styp + a moof + the first 30 frames

  CHECK(plain_camera.run(plain, 255) && chunked_camera.run(chunked, 255));
  CHECK(plain.finish(plain_camera.time) && chunked.finish(chunked_camera.time));

  CHECK_EQ(chunked_sink.segments.size(), size_t(3));
  if (chunked_sink.segments.size() != 3) return;
  CHECK_EQ(chunked_sink.segments[0].info.chunks, 4u);  // 4 s / 1 s
  CHECK_EQ(chunked_sink.segments[1].info.chunks, 4u);
  CHECK_EQ(chunked_sink.segments[2].info.chunks, 2u);  // the 2 s that were left
  CHECK_EQ(chunked_sink.segments[0].info.duration, uint64_t(360000));  // chunks do not change what a segment is
  CHECK_EQ(cmaf_failures(chunked_sink), "");

  // Memory: the segmenter holds one chunk, not one segment.
  CHECK_EQ(plain.peak_buffered(), size_t(4 * (200 + 29 * 20)));  // 4 s of video
  CHECK_EQ(chunked.peak_buffered(), size_t(200 + 29 * 20));      // 1 s of video

  // The same frames come out either way.
  Bytes a, b;
  write_init_segment(track(), a);
  b = a;
  Bytes pm = plain_sink.all(), cm = chunked_sink.all();
  a.insert(a.end(), pm.begin(), pm.end());
  b.insert(b.end(), cm.begin(), cm.end());
  auto ta = read_tracks(a.data(), a.size()), tb = read_tracks(b.data(), b.size());
  CHECK(ta && tb && (*ta)[0].samples.size() == 300 && (*tb)[0].samples.size() == 300);
  if (!ta || !tb || (*ta)[0].samples.size() != 300 || (*tb)[0].samples.size() != 300) return;
  bool same = true;
  for (size_t i = 0; i < 300; i++) {
    const Sample& x = (*ta)[0].samples[i];
    const Sample& y = (*tb)[0].samples[i];
    if (x.size != y.size || x.decode_time != y.decode_time || x.duration != y.duration || x.keyframe != y.keyframe) same = false;
  }
  CHECK(same);
  CHECK_EQ((*ta)[0].fragments.size(), size_t(3));
  CHECK_EQ((*tb)[0].fragments.size(), size_t(10));  // 4 + 4 + 2 moof boxes
}

TEST(segmenter_chunk_costs_100_bytes) {
  // Capture times are never perfectly even: 3000 ticks, give or take one. Then
  // every frame has its own duration and the trun rows are the same with or
  // without chunks — what a chunk adds is exactly its own boxes.
  auto record = [](uint32_t chunk_ms) {
    Collector sink;
    SegmenterConfig c;
    c.chunk_ms = chunk_ms;
    Segmenter s(c, sink);
    uint64_t time = 0;
    for (uint32_t i = 0; i < 120; i++) {
      bool key = i == 0;  // one keyframe: one segment
      Bytes sample = {0, 0, 0, 1, uint8_t(key ? 0x65 : 0x41)};
      s.push(sample.data(), sample.size(), time, key);
      time += 3000 + (i % 3) - 1;  // 2999, 3000, 3001, ...
    }
    s.finish(time);
    return sink.segments.empty() ? size_t(0) : sink.segments[0].bytes.size();
  };
  size_t one = record(0), two = record(2000), four = record(1000), eight = record(500);
  // moof 8 + mfhd 16 + traf 8 + tfhd 20 + tfdt 20 + trun header 20 + mdat header 8 = 100.
  // (The Matter spec budgets 144 bytes per chunk.)
  CHECK_EQ(two - one, size_t(100));
  CHECK_EQ(four - one, size_t(300));
  CHECK_EQ(eight - one, size_t(700));
}

TEST(segmenter_keyframes_come_by_frame_count_not_by_the_clock) {
  // 30.03 fps: a "1 s" keyframe interval is 0.999 s, so the fourth keyframe arrives at 3.996 s.
  // It still ends the 4 s segment; without the 5 % allowance every segment would run to 8 s.
  Collector fast;
  SegmenterConfig c;
  Segmenter s(c, fast);
  Camera camera;
  camera.frame_ticks = 2997;
  CHECK(camera.run(s, 360) && s.finish(camera.time));
  CHECK_EQ(fast.segments.size(), size_t(3));
  if (fast.segments.size() == 3) {
    CHECK_EQ(fast.segments[0].info.frames, 120u);
    CHECK_EQ(fast.segments[0].info.duration, uint64_t(120 * 2997));  // 3.996 s: what the playlist must say
  }
  CHECK_EQ(cmaf_failures(fast), "");

  // A keyframe interval the segment duration is NOT a multiple of (1.5 s into 4 s — the spec forbids
  // this setting): the segment runs on to the next keyframe, 4.5 s. It is never cut inside a GOP.
  Collector odd;
  Segmenter t(c, odd);
  Camera slow;
  slow.gop = 45;
  CHECK(slow.run(t, 270) && t.finish(slow.time));
  CHECK_EQ(odd.segments.size(), size_t(2));
  if (odd.segments.size() == 2) CHECK_EQ(odd.segments[0].info.duration, uint64_t(405000));
  CHECK_EQ(cmaf_failures(odd), "");
}

TEST(segmenter_does_not_make_a_tiny_chunk_before_the_segment_ends) {
  // A keyframe every 31 frames: the segment is due at 4.0 s, its keyframe comes at 4.133 s.
  // A chunk boundary at 4.0 s would leave a chunk of 4 frames; they stay in the last chunk instead.
  Collector sink;
  SegmenterConfig c;
  c.chunk_ms = 1000;
  Segmenter s(c, sink);
  Camera camera;
  camera.gop = 31;
  CHECK(camera.run(s, 248) && s.finish(camera.time));
  CHECK_EQ(sink.segments.size(), size_t(2));
  if (sink.segments.size() != 2) return;
  CHECK_EQ(sink.segments[0].info.frames, 124u);
  CHECK_EQ(sink.segments[0].info.chunks, 4u);  // boundaries at 1, 2 and 3 s; not at 4 s
  CHECK_EQ(cmaf_failures(sink), "");
}

TEST(segmenter_rejects_settings_and_frames_it_cannot_use) {
  std::string error;
  SegmenterConfig c;
  CHECK(Segmenter::validate(c));
  c.segment_ms = 499;
  CHECK(!Segmenter::validate(c, &error));
  CHECK_EQ(error, "SegmentDuration must be 500 to 65500 ms");
  c.segment_ms = 65501;
  CHECK(!Segmenter::validate(c));
  c.segment_ms = 4000;
  c.chunk_ms = 2000;  // exactly half: allowed
  CHECK(Segmenter::validate(c));
  c.chunk_ms = 2001;
  CHECK(!Segmenter::validate(c, &error));
  CHECK_EQ(error, "ChunkDuration must be at most SegmentDuration / 2");

  const Bytes frame = from_hex("00000001 41");
  Collector sink;
  SegmenterConfig ok;
  Segmenter s(ok, sink);
  CHECK(!s.finish(0, &error));
  CHECK_EQ(error, "nothing was recorded");
  CHECK(!s.push(frame.data(), frame.size(), 0, false, &error));  // a P frame cannot start a recording
  CHECK_EQ(error, "a recording must start with a keyframe");
  CHECK(s.push(frame.data(), frame.size(), 0, true));
  CHECK(!s.push(frame.data(), frame.size(), 0, false, &error));  // the same time again
  CHECK(error.find("does not come after 0") != std::string::npos);
  CHECK(sink.segments.size() == 1 && sink.segments[0].bytes.empty());  // nothing yet: the styp goes out with the first moof

  Collector other;
  Segmenter bad(c, other);  // the forbidden chunk setting
  CHECK(!bad.push(frame.data(), frame.size(), 0, true, &error));
  CHECK(other.segments.empty());
}

// Chrome's frames with Chrome's capture times, as 2 s segments with 500 ms chunks.
TEST(segmenter_chromes_frames_as_segments_and_chunks) {
  std::string file = test_data("chrome_6_fragments.mp4");
  const uint8_t* data = reinterpret_cast<const uint8_t*>(file.data());
  auto original = read_tracks(data, file.size());
  CHECK(original && original->size() == 1);
  if (!original || original->size() != 1) return;
  const Track& o = (*original)[0];

  Collector sink;
  SegmenterConfig c;
  c.timescale = o.timescale;  // 30000
  c.segment_ms = 2000;
  c.chunk_ms = 500;
  Segmenter s(c, sink);
  std::string error;
  for (const Sample& f : o.samples) CHECK(s.push(data + f.offset, f.size, f.decode_time, f.keyframe, &error));
  CHECK(s.finish(o.samples.back().decode_time + o.samples.back().duration, &error));
  CHECK_EQ(error, "");

  // Chrome's keyframes are ~1.03 s apart: a 2 s segment holds two GOPs.
  CHECK_EQ(sink.segments.size(), size_t(3));
  if (sink.segments.size() != 3) return;
  CHECK_EQ(sink.segments[0].info.frames, 62u);
  CHECK_EQ(sink.segments[0].info.chunks, 4u);
  CHECK_EQ(sink.segments[0].info.duration, uint64_t(61966));  // to the start of segment 2, in Chrome's own ticks

  VideoTrackConfig config;
  config.timescale = o.timescale;
  config.width = o.width;
  config.height = o.height;
  config.sps = o.avc->sps[0];
  config.pps = o.avc->pps[0];
  Bytes ours;
  CHECK(write_init_segment(config, ours));
  Bytes media = sink.all();
  ours.insert(ours.end(), media.begin(), media.end());
  auto report = check_cmaf(ours.data(), ours.size(), &error);
  CHECK(report.has_value());
  if (!report) return;
  CHECK_EQ(report->failures(), size_t(0));
  auto tracks = read_tracks(ours.data(), ours.size());
  CHECK(tracks && (*tracks)[0].samples.size() == 180);
}

// Fix in C1.12: segments end on a fixed grid (first start + k × SegmentDuration),
// not "SegmentDuration after the previous cut", so overshoots cannot add up.
TEST(segmenter_boundaries_stay_on_the_grid) {
  // Keyframes every 1.5 s, 4 s segments: measured from the previous cut, segment 5 would
  // start at 18 s. On the grid the segments vary but come back to it.
  Collector sink;
  SegmenterConfig c;
  Segmenter s(c, sink);
  Camera camera;
  camera.gop = 45;  // 1.5 s at 30 fps
  CHECK(camera.run(s, 30 * 30) && s.finish(camera.time));  // 30 s
  std::vector<uint64_t> starts;
  for (const auto& seg : sink.segments) starts.push_back(seg.info.start);
  const uint64_t expected[] = {0, 405000, 810000, 1080000, 1485000, 1890000, 2160000, 2565000};  // 0, 4.5, 9, 12, 16.5, 21, 24, 28.5 s
  CHECK_EQ(starts.size(), size_t(8));
  for (size_t k = 0; k < starts.size() && k < 8; k++) CHECK_EQ(starts[k], expected[k]);
  // Every start lies within one keyframe interval after its grid point k × 4 s.
  bool on_grid = true;
  for (size_t k = 0; k < starts.size(); k++)
    if (starts[k] < k * 360000 || starts[k] - k * 360000 >= 135000) on_grid = false;
  CHECK(on_grid);
  CHECK_EQ(cmaf_failures(sink), "");

  // 30.03 fps for an hour: 3.996 s segments would drift 4 ms each, 3.6 s by the end. On the grid
  // every ~50th segment is one keyframe interval longer and the drift stays bounded: a start lies
  // at most the 5 % allowance before its grid point, and less than one keyframe interval after it.
  Collector hour;
  Segmenter t(c, hour);
  Camera fast;
  fast.frame_ticks = 2997;
  CHECK(fast.run(t, 30 * 3600) && t.finish(fast.time));
  uint64_t early = 0, late = 0, longest = 0;
  for (size_t k = 0; k < hour.segments.size(); k++) {
    const SegmentInfo& info = hour.segments[k].info;
    uint64_t grid = k * 360000;
    if (info.start < grid && grid - info.start > early) early = grid - info.start;
    if (info.start >= grid && info.start - grid > late) late = info.start - grid;
    if (k + 1 < hour.segments.size() && info.duration > longest) longest = info.duration;
  }
  CHECK(early <= 18000);       // at most 0.2 s before its grid point (measured: exactly 0.2 s)
  CHECK(late < 30 * 2997);     // less than one keyframe interval after it (measured: 0.798 s of 0.999 s)
  CHECK_EQ(longest, uint64_t(150 * 2997));     // the catch-up segment: 5 keyframe intervals, 4.995 s
  CHECK(hour.segments.size() >= 899 && hour.segments.size() <= 901);  // an hour of 4 s segments
}

// Found in review: numbers count segments, slots count SegmentDurations. A missed keyframe
// makes one segment span two slots, and the numbers stay one behind from then on.
TEST(segmenter_reports_when_numbers_fall_behind_the_grid) {
  auto run = [](uint32_t segment_ms, uint32_t gop, uint32_t missing, Collector& sink) {
    SegmenterConfig c;
    c.segment_ms = segment_ms;
    Segmenter s(c, sink);
    uint64_t time = 0;
    for (uint32_t i = 0; i < 30 * 16; i++, time += 3000) {  // 16 s at 30 fps
      bool key = i % gop == 0 && i != missing;
      Bytes sample = {0, 0, 0, 1, uint8_t(key ? 0x65 : 0x41)};
      s.push(sample.data(), sample.size(), time, key);
    }
    s.finish(time);
    std::string slots;
    for (const auto& seg : sink.segments) slots += std::to_string(seg.info.number) + ":" + std::to_string(seg.info.slot) + " ";
    return std::make_pair(slots, s.slots_skipped());
  };

  // Keyframes every 1 s, 4 s segments, the keyframe at 8 s missing: segment 2 runs 4–9 s, one
  // second long — but segment 3 still starts in slot 2. Nothing is lost while a keyframe interval
  // is shorter than a segment: the grid absorbs it.
  Collector a;
  auto harmless = run(4000, 30, 240, a);
  CHECK_EQ(harmless.first, "1:0 2:1 3:2 4:3 ");
  CHECK_EQ(harmless.second, uint64_t(0));

  // Keyframe interval = segment duration (2 s), the keyframe at 4 s missing: segment 2 runs 2–6 s
  // and covers slots 1 AND 2; segment 3 starts at 6 s in slot 3. From then on every number is one
  // behind its slot — a manifest with one nominal duration now points at the wrong segments.
  Collector b;
  auto lost = run(2000, 60, 120, b);
  CHECK_EQ(lost.first, "1:0 2:1 3:3 4:4 5:5 6:6 7:7 ");
  CHECK_EQ(lost.second, uint64_t(1));

  // A keyframe interval longer than the segment (3 s under 2 s): every segment spans 1.5 slots.
  Collector long_gop;
  SegmenterConfig two;
  two.segment_ms = 2000;
  Segmenter t(two, long_gop);
  Camera camera;
  camera.gop = 90;
  CHECK(camera.run(t, 30 * 12) && t.finish(camera.time));
  CHECK_EQ(long_gop.segments.size(), size_t(4));
  CHECK_EQ(long_gop.segments[3].info.slot, uint64_t(4));  // starts at 9 s: slot 4 of 2 s ...
  CHECK_EQ(t.slots_skipped(), uint64_t(1));               // ... but it is the 4th segment (index 3)

  // The timescale is checked too (found in review: 0 ticks per segment divided by zero).
  SegmenterConfig coarse;
  coarse.timescale = 1;
  coarse.segment_ms = 500;
  std::string error;
  CHECK(!Segmenter::validate(coarse, &error));
  CHECK(error.find("too coarse") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Step C1.15c — what DASH-IF Live Media Ingest asks the segments to carry.
// ---------------------------------------------------------------------------

namespace {

// The top-level boxes of a segment, in order: "styp prft moof mdat ".
std::string top_boxes(const Bytes& bytes) {
  std::string out;
  walk(bytes.data(), bytes.size(), [&](const Box& b) {
    if (b.depth == 0) out += fourcc_text(b.type) + " ";
  });
  return out;
}

// Hex written in groups for reading, without the spaces.
std::string unspaced(std::string hex) {
  hex.erase(std::remove(hex.begin(), hex.end(), ' '), hex.end());
  return hex;
}

// The bytes of the n-th top-level box of a type (0 = the first), as hex.
std::string box_hex(const Bytes& bytes, const char (&type)[5], size_t n = 0) {
  std::string out;
  size_t seen = 0;
  walk(bytes.data(), bytes.size(), [&](const Box& b) {
    if (b.depth == 0 && b.type == fourcc(type) && seen++ == n) out = to_hex(bytes.data() + b.offset, size_t(b.size));
  });
  return out;
}

}  // namespace

TEST(segmenter_ntp_time_counts_from_1900) {
  // 32 bits of seconds since 1900-01-01, 32 bits of fraction. 1970 is 2208988800 s later.
  CHECK_EQ(ntp_timestamp(0), uint64_t(0x83aa7e80) << 32);
  CHECK_EQ(ntp_timestamp(1500000), uint64_t(0x83aa7e81) << 32 | 0x80000000);  // 1.5 s: half of 2^32
  CHECK_EQ(ntp_timestamp(1765000000000000), uint64_t(0xecde41c0) << 32);    // December 2025
  CHECK_EQ(ntp_timestamp(1765000000033000) & 0xffffffff, uint64_t(0x0872b020)); // + 33 ms
}

TEST(segmenter_writes_prft_before_every_moof_and_marks_later_chunks) {
  // 2 s segments of two 1 s chunks, 30 fps, a keyframe every 2 s, 4 s recorded. The pair of
  // times: media time 0 was captured at 1970 + 0 — an epoch timeline, so wall-clock = media time.
  Collector sink;
  SegmenterConfig c;
  c.segment_ms = 2000;
  c.chunk_ms = 1000;
  c.prft = SegmenterConfig::WallClock{0, 0};
  c.chunk_styp = true;
  Segmenter s(c, sink);
  Camera camera;
  camera.gop = 60;
  std::string error;
  CHECK(camera.run(s, 120, &error) && s.finish(camera.time, &error));
  CHECK_EQ(error, "");
  CHECK_EQ(sink.segments.size(), size_t(2));
  if (sink.segments.size() != 2) return;
  const Bytes& second = sink.segments[1].bytes;

  // Every moof has its prft in front; the second chunk is marked as one.
  CHECK_EQ(top_boxes(second), "styp prft moof mdat styp prft moof mdat ");
  CHECK_EQ(box_hex(second, "styp", 0), unspaced("00000018 73747970 6d736468 00000000 6d736468 636d6673"));
  CHECK_EQ(box_hex(second, "styp", 1), unspaced("00000014 73747970 636d666c 00000000 636d666c"));
  // prft: 32 bytes, version 1, flags 24 (captured); track 1; 1970 + 3 s; media time 270000 (3 s).
  CHECK_EQ(box_hex(second, "prft", 1), unspaced("00000020 70726674 01000018 00000001 83aa7e83 00000000 00000000 00041eb0"));
  CHECK(sink.segments[1].info.last);   // finish() ended it
  CHECK(!sink.segments[0].info.last);
  CHECK_EQ(sink.segments[1].info.bytes, second.size());

  // Still one valid CMAF track.
  CHECK_EQ(cmaf_failures(sink), "");
}

TEST(segmenter_grid_from_an_origin_numbers_segments_by_their_slot) {
  // An epoch timeline in miniature: the grid starts at media time 0, the recording at 5 s.
  // 2 s segments, keyframes every second. The first segment starts inside slot 2 (4–6 s), so it
  // is numbered 2 and ends at the next grid point, 6 s: it lasts 1 s. Then 6–8 s is 3, 8–10 s is 4.
  Collector sink;
  SegmenterConfig c;
  c.segment_ms = 2000;
  c.grid_origin = 0;
  c.first_segment = 0;  // segment K covers K × 2 s
  CHECK_EQ(Segmenter::first_number(c, 450000), uint64_t(2));
  Segmenter s(c, sink);
  Camera camera;
  camera.time = 450000;  // 5 s
  std::string error;
  CHECK(camera.run(s, 150, &error) && s.finish(camera.time, &error));
  CHECK_EQ(error, "");
  std::string seen;
  for (const auto& seg : sink.segments)
    seen += std::to_string(seg.info.number) + "@" + std::to_string(seg.info.start / 90000) + "+" +
            std::to_string(seg.info.duration / 90000) + " ";
  CHECK_EQ(seen, "2@5+1 3@6+2 4@8+2 ");
  CHECK_EQ(s.slots_skipped(), uint64_t(0));  // numbers and slots agree

  // A frame before the origin cannot be on its grid.
  SegmenterConfig late = c;
  late.grid_origin = 900000;
  Collector other;
  Segmenter t(late, other);
  Bytes key = {0, 0, 0, 1, 0x65};
  CHECK(!t.push(key.data(), key.size(), 450000, true, &error));
  CHECK(error.find("before the grid's origin") != std::string::npos);
}

TEST(segmenter_last_segment_gets_its_brand_afterwards) {
  Collector sink;
  SegmenterConfig c;
  c.segment_ms = 1000;
  Segmenter s(c, sink);
  Camera camera;
  CHECK(camera.run(s, 45) && s.finish(camera.time));
  CHECK_EQ(sink.segments.size(), size_t(2));
  if (sink.segments.size() != 2) return;
  Bytes last = sink.segments[1].bytes;
  const size_t before = last.size();

  // styp grows by one brand; everything after it is the same bytes, moved by 4.
  std::string error;
  CHECK(add_segment_brand(last, "lmsg", &error));
  CHECK_EQ(last.size(), before + 4);
  CHECK_EQ(box_hex(last, "styp"), unspaced("0000001c 73747970 6d736468 00000000 6d736468 636d6673 6c6d7367"));
  CHECK(std::equal(last.begin() + 28, last.end(), sink.segments[1].bytes.begin() + 24));
  CHECK(add_segment_brand(last, "lmsg"));  // already there: not twice
  CHECK_EQ(last.size(), before + 4);

  // A player still reads the track: the offsets in a segment count from its own moof.
  sink.segments[1].bytes = last;
  CHECK_EQ(cmaf_failures(sink), "");

  Bytes no_styp = {0, 0, 0, 8, 'm', 'o', 'o', 'f'};
  CHECK(!add_segment_brand(no_styp, "lmsg", &error));
  CHECK(error.find("does not start with a styp") != std::string::npos);
}

TEST(segmenter_styp_waits_for_the_first_moof_so_brands_can_still_be_added) {
  // Step C1.18b. A segment that is sent while it is being made: the styp leaves with the first
  // chunk, so a brand found after the segment started (slat, for filler) still fits; once the
  // first chunk has gone it is too late. And the recording's last chunk can say lmsg in-band.
  Collector sink;
  SegmenterConfig c;
  c.segment_ms = 2000;
  c.chunk_ms = 500;
  c.chunk_styp = true;
  c.last_brand_in_band = true;
  Segmenter s(c, sink);
  Camera camera;
  camera.gop = 60;
  CHECK(camera.run(s, 1));
  CHECK(s.add_brand("slat"));                 // the styp is not written yet
  CHECK(camera.run(s, 20));                   // the first 500 ms chunk has closed
  CHECK(!s.add_brand("abcd"));                // too late now
  CHECK(camera.run(s, 69) && s.finish(camera.time));  // 3 s: segment 2 has two chunks
  CHECK_EQ(sink.segments.size(), size_t(2));
  if (sink.segments.size() != 2) return;
  CHECK_EQ(box_hex(sink.segments[0].bytes, "styp"), unspaced("0000001c 73747970 6d736468 00000000 6d736468 636d6673 736c6174"));
  // The last segment: its first styp plain (it left before finish()), lmsg in the last chunk's cmfl styp.
  CHECK_EQ(box_hex(sink.segments[1].bytes, "styp", 0), unspaced("00000018 73747970 6d736468 00000000 6d736468 636d6673"));
  CHECK_EQ(box_hex(sink.segments[1].bytes, "styp", 1), unspaced("00000018 73747970 636d666c 00000000 636d666c 6c6d7367"));
  CHECK_EQ(cmaf_failures(sink), "");

  // A one-chunk last segment: lmsg in its own (first) styp, which finish() writes.
  Collector one;
  SegmenterConfig d = c;
  d.chunk_ms = 0;
  Segmenter t(d, one);
  Camera cam2;
  CHECK(cam2.run(t, 30) && t.finish(cam2.time));
  CHECK_EQ(box_hex(one.segments[0].bytes, "styp"), unspaced("0000001c 73747970 6d736468 00000000 6d736468 636d6673 6c6d7367"));
}

// ---------------------------------------------------------------------------
// C1.25c: the segment index (sidx) of an unchunked segment
// ---------------------------------------------------------------------------

namespace {
// The first box of `type` in `bytes`: its offset, or bytes.size().
size_t find_box(const Bytes& bytes, const char* type) {
  for (size_t at = 0; at + 8 <= bytes.size();) {
    const uint32_t size = uint32_t(bytes[at]) << 24 | uint32_t(bytes[at + 1]) << 16 | uint32_t(bytes[at + 2]) << 8 | bytes[at + 3];
    if (std::equal(type, type + 4, bytes.begin() + std::ptrdiff_t(at + 4))) return at;
    if (size < 8) break;
    at += size;
  }
  return bytes.size();
}
uint32_t be32(const Bytes& b, size_t at) {
  return uint32_t(b[at]) << 24 | uint32_t(b[at + 1]) << 16 | uint32_t(b[at + 2]) << 8 | b[at + 3];
}
}  // namespace

TEST(segmenter_an_unchunked_segment_is_indexed_and_a_chunked_one_is_not) {
  Collector whole, chunked;
  SegmenterConfig c;
  c.segment_ms = 1000;
  c.index = true;  // off by default
  Segmenter s(c, whole);
  Camera cam;
  CHECK(cam.run(s, 75) && s.finish(cam.time));
  CHECK_EQ(whole.segments.size(), size_t(3));
  CmafReport report;
  CHECK_EQ(cmaf_failures(whole, &report), "");
  const CmafFinding* index = report.find("sidx");
  CHECK(index && index->verdict == Verdict::pass && index->detail == "3 index(es)");
  // The first segment: styp (with msix), sidx, moof; the index names exactly 30 frames of 3000 ticks
  // and the moof + mdat right behind it.
  const Bytes& seg = whole.segments[0].bytes;
  const size_t sidx = find_box(seg, "sidx"), moof = find_box(seg, "moof");
  CHECK(sidx < seg.size() && moof == sidx + 52);
  if (sidx + 52 > seg.size()) return;
  CHECK_EQ(be32(seg, sidx + 8 + 4 + 8 + 8), uint32_t(0));                 // first_offset (low word): 0
  CHECK_EQ(be32(seg, sidx + 8 + 32) & 0x7fffffffu, uint32_t(seg.size() - moof));  // referenced_size
  CHECK_EQ(be32(seg, sidx + 8 + 36), uint32_t(30 * 3000));                // subsegment_duration
  CHECK_EQ(be32(seg, sidx + 8 + 40), uint32_t(0x90000000u));              // starts with SAP type 1
  CHECK(box_hex(seg, "styp").find("6d736978") != std::string::npos);      // msix

  SegmenterConfig d = c;
  d.chunk_ms = 250;
  Segmenter t(d, chunked);
  Camera cam2;
  CHECK(cam2.run(t, 75) && t.finish(cam2.time));
  for (const auto& sg : chunked.segments) CHECK(find_box(sg.bytes, "sidx") == sg.bytes.size());
  CHECK_EQ(cmaf_failures(chunked), "");

  // The default: no index, and no msix.
  Collector plain;
  SegmenterConfig e;
  e.segment_ms = 1000;
  Segmenter u(e, plain);
  Camera cam3;
  CHECK(cam3.run(u, 30) && u.finish(cam3.time));
  for (const auto& sg : plain.segments) {
    CHECK(find_box(sg.bytes, "sidx") == sg.bytes.size());
    CHECK(box_hex(sg.bytes, "styp").find("6d736978") == std::string::npos);
  }
}

TEST(cmaf_check_follows_a_two_level_index_and_refuses_one_that_points_outside) {
  // One indexed segment (no prft): styp | sidx | moof | mdat.
  Collector sink;
  SegmenterConfig c;
  c.segment_ms = 1000;
  c.index = true;
  Segmenter s(c, sink);
  Camera cam;
  CHECK(cam.run(s, 30) && s.finish(cam.time));
  CHECK_EQ(sink.segments.size(), size_t(1));
  if (sink.segments.empty()) return;
  const Bytes seg = sink.segments[0].bytes;
  const size_t inner = find_box(seg, "sidx");
  CHECK(inner + 52 <= seg.size());
  if (inner + 52 > seg.size()) return;
  const uint32_t media = uint32_t(seg.size() - inner - 52);  // moof + mdat
  // An outer index in front of it, as in a hierarchical index: reference 1 (type 1) is the inner
  // sidx (52 bytes), reference 2 (type 0) the media — they lie back to back.
  Bytes outer = {0, 0, 0, 64, 's', 'i', 'd', 'x', 1, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0x5f, 0x90};
  outer.insert(outer.end(), 16, 0);  // earliest_presentation_time, first_offset: 0
  for (uint8_t v : {0, 0, 0, 2}) outer.push_back(v);  // reserved, reference_count 2
  auto ref = [&](uint32_t word, uint32_t duration, uint32_t sap) {
    for (uint32_t v : {word, duration, sap})
      for (int i = 3; i >= 0; i--) outer.push_back(uint8_t(v >> (8 * i)));
  };
  ref(0x80000000u | 52, 30 * 3000, 0x90000000u);
  ref(media, 30 * 3000, 0x90000000u);
  Collector two = sink;
  two.segments[0].bytes.insert(two.segments[0].bytes.begin() + std::ptrdiff_t(inner), outer.begin(), outer.end());
  CmafReport report;
  CHECK_EQ(cmaf_failures(two, &report), "");
  const CmafFinding* index = report.find("sidx");
  CHECK(index && index->detail == "2 index(es)");

  // first_offset pointing past the end of the input (an untrusted upload): refused, not followed.
  Collector far = sink;
  Bytes& b = far.segments[0].bytes;
  for (int i = 0; i < 8; i++) b[inner + 8 + 16 + size_t(i)] = 0xff;  // first_offset = 2^64 - 1
  CHECK_EQ(cmaf_failures(far, &report), "sidx");
  index = report.find("sidx");
  CHECK(index && index->detail.find("points past the input") != std::string::npos);
}
