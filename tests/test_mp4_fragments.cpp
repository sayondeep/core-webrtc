// Step C1.3 — fragmented MP4: moof, mfhd, traf, tfhd, tfdt, trun, and the
// defaults in moov/mvex/trex (src/mp4/fragment.h).

#include <string>
#include <vector>

#include "core/bytes.h"
#include "mp4/box.h"
#include "mp4/fragment.h"
#include "mp4/sample_table.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::mp4;

// ---------------------------------------------------------------------------
// Building boxes by hand.
// ---------------------------------------------------------------------------
static Bytes box(const char (&type)[5], const Bytes& payload) {
  ByteWriter w;
  w.u32(uint32_t(8 + payload.size()));
  w.u32(fourcc(type));
  w.bytes(payload.data(), payload.size());
  return w.buffer();
}
static Bytes full_box(const char (&type)[5], uint8_t version, uint32_t flags, const Bytes& payload) {
  ByteWriter w;
  w.u32(uint32_t(version) << 24 | flags);
  w.bytes(payload.data(), payload.size());
  return box(type, w.buffer());
}
static Bytes cat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}
static Bytes u32s(std::initializer_list<uint32_t> values) {
  ByteWriter w;
  for (uint32_t v : values) w.u32(v);
  return w.buffer();
}

constexpr uint32_t kPFrame = 0x01010000;  // depends on others, not a keyframe
constexpr uint32_t kIFrame = 0x02000000;  // depends on nothing, a keyframe

// The init part: one video track (id 1, 1000 ticks/s) with EMPTY tables, and
// trex defaults "40 ticks, size 0, a P frame" — which fragments may override.
static Bytes init(bool with_trex = true) {
  Bytes tkhd = full_box("tkhd", 0, 0, u32s({0, 0, 1, 0, 0}));
  Bytes mdhd = full_box("mdhd", 0, 0, u32s({0, 0, 1000, 0, 0}));
  Bytes hdlr = full_box("hdlr", 0, 0, cat({u32s({0, fourcc("vide"), 0, 0, 0}), Bytes{0}}));
  Bytes stbl = box("stbl", full_box("stsz", 0, 0, u32s({0, 0})));
  Bytes trak = box("trak", cat({tkhd, box("mdia", cat({mdhd, hdlr, box("minf", stbl)}))}));
  //                                          track  description  duration  size  flags
  Bytes mvex = box("mvex", full_box("trex", 0, 0, u32s({1, 1, 40, 0, kPFrame})));
  return box("moov", with_trex ? cat({trak, mvex}) : trak);
}

// One moof + mdat. The trun's data offset is filled in to point at the first
// byte of the mdat payload (counted from the moof, as default-base-is-moof says).
struct Frag {
  uint32_t sequence = 1;
  uint32_t track = 1;
  uint32_t tfhd_flags = kTfhdDefaultBaseIsMoof;
  Bytes tfhd_fields;               // the optional fields after the track id
  bool tfdt = true;
  uint64_t start = 0;              // tfdt value
  uint8_t trun_version = 0;
  uint32_t trun_flags = kTrunDataOffset;
  uint32_t count = 0;
  Bytes first_flags;               // with kTrunFirstSampleFlags
  Bytes rows;
  Bytes media;                     // mdat payload
  int32_t shift = 0;               // added to the data offset, to break it

  Bytes moof(uint32_t data_offset) const {
    Bytes trun = u32s({count});
    if (trun_flags & kTrunDataOffset) trun = cat({trun, u32s({data_offset})});
    trun = cat({trun, first_flags, rows});
    ByteWriter t;
    t.u32(uint32_t(start >> 32));
    t.u32(uint32_t(start));
    Bytes traf = box("traf", cat({full_box("tfhd", 0, tfhd_flags, cat({u32s({track}), tfhd_fields})),
                                  tfdt ? full_box("tfdt", 1, 0, t.buffer()) : Bytes{},
                                  full_box("trun", trun_version, trun_flags, trun)}));
    return box("moof", cat({full_box("mfhd", 0, 0, u32s({sequence})), traf}));
  }
  Bytes build() const {
    size_t moof_size = moof(0).size();
    return cat({moof(uint32_t(int64_t(moof_size) + 8 + shift)), box("mdat", media)});
  }
};

static std::optional<std::vector<Track>> read(const Bytes& file, std::string* error = nullptr) {
  return read_tracks(file.data(), file.size(), error);
}

// ---------------------------------------------------------------------------
// Sample flags
// ---------------------------------------------------------------------------
TEST(mp4_sample_flags_say_keyframe_or_not) {
  SampleFlags i = decode_sample_flags(kIFrame);  // Chrome's first-sample flags
  CHECK_EQ(int(i.depends_on), 2);  // depends on no other frame
  CHECK(i.keyframe());

  SampleFlags p = decode_sample_flags(kPFrame);  // Chrome's tfhd default
  CHECK_EQ(int(p.depends_on), 1);  // depends on other frames
  CHECK(p.non_sync);
  CHECK(!p.keyframe());

  CHECK(decode_sample_flags(0).keyframe());  // all zero: "unknown", and a keyframe
  CHECK_EQ(encode_sample_flags(i), kIFrame);
  CHECK_EQ(encode_sample_flags(p), kPFrame);
  CHECK_EQ(encode_sample_flags(decode_sample_flags(0x0c5fabcd)), 0x0c5fabcdu);  // every field, round trip
}

// ---------------------------------------------------------------------------
// Two fragments that use all three levels of defaults
// ---------------------------------------------------------------------------
//   fragment 1: tfdt 1000 · sizes per row · durations from trex (40)
//               · flags: first frame from the trun header, the rest from trex
//   fragment 2: no tfdt (carries on) · no rows at all: size 5 and duration 20
//               from tfhd · flags from trex
TEST(mp4_fragments_take_values_from_trun_then_tfhd_then_trex) {
  Frag a;
  a.sequence = 1;
  a.start = 1000;
  a.trun_flags = kTrunDataOffset | kTrunFirstSampleFlags | kTrunSize;
  a.count = 3;
  a.first_flags = u32s({kIFrame});
  a.rows = u32s({6, 3, 4});
  a.media = Bytes(13, 0xaa);

  Frag b;
  b.sequence = 2;
  b.tfdt = false;
  b.tfhd_flags = kTfhdDefaultBaseIsMoof | kTfhdDefaultDuration | kTfhdDefaultSize;
  b.tfhd_fields = u32s({20, 5});
  b.count = 2;
  b.media = Bytes(10, 0xbb);

  Bytes head = init(), first = a.build(), second = b.build();
  std::string error;
  auto tracks = read(cat({head, first, second}), &error);
  CHECK_EQ(error, "");
  if (!tracks || tracks->size() != 1) return;
  const Track& t = (*tracks)[0];
  CHECK_EQ(t.samples.size(), size_t(5));
  CHECK_EQ(t.fragments.size(), size_t(2));
  if (t.samples.size() != 5 || t.fragments.size() != 2) return;

  const uint32_t sizes[] = {6, 3, 4, 5, 5};
  const uint32_t durations[] = {40, 40, 40, 20, 20};
  const uint64_t decode[] = {1000, 1040, 1080, 1120, 1140};  // fragment 2 starts where 1 ended
  const uint32_t fragment[] = {1, 1, 1, 2, 2};
  std::string keys;
  for (size_t i = 0; i < 5; i++) {
    CHECK_EQ(t.samples[i].size, sizes[i]);
    CHECK_EQ(t.samples[i].duration, durations[i]);
    CHECK_EQ(t.samples[i].decode_time, decode[i]);
    CHECK_EQ(t.samples[i].fragment, fragment[i]);
    keys += t.samples[i].keyframe ? "K" : ".";
  }
  CHECK_EQ(keys, "K....");

  // Frames lie back to back from the first byte of each mdat payload.
  uint64_t mdat1 = head.size() + first.size() - a.media.size();
  uint64_t mdat2 = head.size() + first.size() + second.size() - b.media.size();
  CHECK_EQ(t.samples[0].offset, mdat1);
  CHECK_EQ(t.samples[2].offset, mdat1 + 9);
  CHECK_EQ(t.samples[3].offset, mdat2);
  CHECK_EQ(t.samples[4].offset, mdat2 + 5);

  // The timeline, per fragment.
  const Fragment& f1 = t.fragments[0];
  const Fragment& f2 = t.fragments[1];
  CHECK_EQ(f1.sequence, 1u);
  CHECK_EQ(f1.moof_offset, uint64_t(head.size()));
  CHECK(f1.has_tfdt);
  CHECK_EQ(f1.decode_time, uint64_t(1000));
  CHECK_EQ(f1.sample_count, size_t(3));
  CHECK_EQ(f2.sequence, 2u);
  CHECK(!f2.has_tfdt);
  CHECK_EQ(f2.decode_time, uint64_t(1120));
  CHECK_EQ(f2.expected_time, uint64_t(1120));
  CHECK_EQ(f2.first_sample, size_t(3));
}

TEST(mp4_fragment_tfdt_can_jump_and_flags_can_be_per_row) {
  Frag a;
  a.start = 0;
  a.trun_flags = kTrunDataOffset | kTrunSize | kTrunFlags;
  a.count = 2;
  a.rows = u32s({4, kIFrame, 4, kPFrame});
  a.media = Bytes(8, 0);
  Frag b = a;
  b.sequence = 5;      // numbers may skip (a lost fragment), but never go back
  b.start = 500;       // the first fragment ended at 80: a gap of 420 ticks
  b.rows = u32s({4, kPFrame, 4, kIFrame});

  auto tracks = read(cat({init(), a.build(), b.build()}));
  CHECK(tracks && (*tracks)[0].fragments.size() == 2);
  if (!tracks || (*tracks)[0].fragments.size() != 2) return;
  const Track& t = (*tracks)[0];
  std::string keys;
  for (const Sample& s : t.samples) keys += s.keyframe ? "K" : ".";
  CHECK_EQ(keys, "K..K");
  CHECK_EQ(t.fragments[1].decode_time, uint64_t(500));
  CHECK_EQ(t.fragments[1].expected_time, uint64_t(80));  // what mp4_extract reports as a gap
}

TEST(mp4_fragment_composition_offsets_are_signed_in_version_1) {
  Frag a;
  a.trun_version = 1;
  a.trun_flags = kTrunDataOffset | kTrunSize | kTrunCompositionOffset;
  a.count = 2;
  a.rows = u32s({4, 80, 4, uint32_t(-40)});  // shown 80 ticks later; shown 40 ticks EARLIER
  a.media = Bytes(8, 0);
  auto tracks = read(cat({init(), a.build()}));
  CHECK(tracks && (*tracks)[0].samples.size() == 2);
  if (!tracks || (*tracks)[0].samples.size() != 2) return;
  CHECK_EQ((*tracks)[0].samples[0].display_offset, int64_t(80));
  CHECK_EQ((*tracks)[0].samples[1].display_offset, int64_t(-40));

  a.trun_version = 0;  // the same bits, unsigned: four billion ticks later
  tracks = read(cat({init(), a.build()}));
  CHECK(tracks && (*tracks)[0].samples[1].display_offset == int64_t(0xffffffd8));
}

// ---------------------------------------------------------------------------
// Broken fragments
// ---------------------------------------------------------------------------
TEST(mp4_fragments_that_lie_are_rejected) {
  auto rejected = [](const Bytes& file, const char* expect) {
    std::string error;
    bool failed = !read(file, &error);
    bool matches = error.find(expect) != std::string::npos;
    if (!failed || !matches) std::printf("      expected \"%s\", got \"%s\"\n", expect, error.c_str());
    return failed && matches;
  };
  Frag good;
  good.trun_flags = kTrunDataOffset | kTrunSize;
  good.count = 2;
  good.rows = u32s({4, 4});
  good.media = Bytes(8, 0);
  CHECK(read(cat({init(), good.build()})).has_value());

  Frag f = good;  // sequence numbers going back: a fragment replayed or out of order
  f.sequence = 1;
  Frag g = good;
  g.sequence = 2;
  CHECK(rejected(cat({init(), g.build(), f.build()}), "sequence number 1 after 2"));

  f = good;  // the count says 3, two rows follow
  f.count = 3;
  CHECK(rejected(cat({init(), f.build()}), "trun rows do not match its count of 3"));

  f = good;  // data offset 4 bytes too far: the second frame runs past the mdat
  f.shift = 4;
  CHECK(rejected(cat({init(), f.build()}), "lies outside every mdat"));

  f = good;  // data offset pointing back into the moof itself
  f.shift = -20;
  CHECK(rejected(cat({init(), f.build()}), "lies outside every mdat"));

  f = good;  // a fragment for a track moov never described
  f.track = 9;
  CHECK(rejected(cat({init(), f.build()}), "track 9, which moov does not have"));

  CHECK(rejected(cat({init(false), good.build()}), "no trex for track 1"));

  f = good;  // "four billion frames of 5 bytes", no rows: must not make room for them
  f.trun_flags = kTrunDataOffset;
  f.tfhd_flags = kTfhdDefaultBaseIsMoof | kTfhdDefaultSize;
  f.tfhd_fields = u32s({5});
  f.count = 0xffffffff;
  f.rows = {};
  CHECK(rejected(cat({init(), f.build()}), "do not fit in the file"));

  f = good;  // tfhd says a default size follows; it does not
  f.tfhd_flags = kTfhdDefaultBaseIsMoof | kTfhdDefaultSize;
  CHECK(rejected(cat({init(), f.build()}), "tfhd shorter than its flags say"));
}

// ---------------------------------------------------------------------------
// The real Chrome recording (web/record.html)
// ---------------------------------------------------------------------------
TEST(mp4_chrome_fragment_holds_60_frames_with_capture_times) {
  std::string file = test_data("chrome_fragmented.mp4");
  const uint8_t* data = reinterpret_cast<const uint8_t*>(file.data());
  std::string error;
  auto tracks = read_tracks(data, file.size(), &error);
  CHECK_EQ(error, "");
  if (!tracks || tracks->size() != 1) return;
  const Track& t = (*tracks)[0];
  CHECK_EQ(t.fragments.size(), size_t(1));
  CHECK_EQ(t.samples.size(), size_t(60));  // 24-byte trun header + 60 rows x 8 bytes = 504
  if (t.fragments.size() != 1 || t.samples.size() != 60 || !t.avc) return;

  const Fragment& f = t.fragments[0];
  CHECK_EQ(f.sequence, 1u);
  CHECK_EQ(f.moof_offset, uint64_t(752));
  CHECK(f.has_tfdt);
  CHECK_EQ(f.decode_time, uint64_t(0));

  // moof at 752 + data offset 584 = 1336: just after the mdat header (1328 + 8).
  CHECK_EQ(t.samples[0].offset, uint64_t(1336));
  CHECK_EQ(t.samples[0].size, 367u);
  // Capture times, not a fixed rate: 1180, 998, 1000, 999 ... ticks at 30000/s.
  CHECK_EQ(t.samples[0].duration, 1180u);
  CHECK_EQ(t.samples[1].duration, 998u);
  CHECK_EQ(t.samples[2].duration, 1000u);

  std::string keys;
  uint64_t bytes = 0;
  for (const Sample& s : t.samples) {
    keys += s.keyframe ? "K" : ".";
    bytes += s.size;
  }
  CHECK_EQ(keys, "K" + std::string(59, '.'));  // trun header flags for frame 1, tfhd default for the rest
  CHECK_EQ(bytes, uint64_t(11011));            // exactly the mdat payload
  CHECK_EQ(t.samples[59].decode_time + t.samples[59].duration, uint64_t(60150));  // 2.005 s

  // Every frame's NAL lengths fill it exactly; the first is an IDR.
  Bytes h264;
  std::vector<uint8_t> first;
  bool all = true;
  for (size_t i = 0; i < 60; i++) {
    const Sample& s = t.samples[i];
    if (!append_annex_b(*t.avc, data + s.offset, s.size, s.keyframe, h264, i == 0 ? &first : nullptr)) all = false;
  }
  CHECK(all);
  CHECK(!first.empty() && first.back() == 5);
}

// tests/data/chrome_6_fragments.mp4: web/record.html?seconds=6&w=320&h=240&kbps=300&key=1000
// — a keyframe every second, and Chrome starts a new fragment at each one.
TEST(mp4_chrome_starts_a_fragment_at_every_keyframe) {
  std::string file = test_data("chrome_6_fragments.mp4");
  std::string error;
  auto tracks = read_tracks(reinterpret_cast<const uint8_t*>(file.data()), file.size(), &error);
  CHECK_EQ(error, "");
  if (!tracks || tracks->size() != 1) return;
  const Track& t = (*tracks)[0];
  CHECK_EQ(t.samples.size(), size_t(180));  // 6 s at 30 fps
  CHECK_EQ(t.fragments.size(), size_t(6));
  if (t.fragments.size() != 6) return;

  for (size_t i = 0; i < 6; i++) {
    const Fragment& f = t.fragments[i];
    CHECK_EQ(f.sequence, uint32_t(i + 1));
    CHECK(f.has_tfdt);
    CHECK(t.samples[f.first_sample].keyframe);  // every piece can be played on its own
    for (size_t k = f.first_sample + 1; k < f.first_sample + f.sample_count; k++)
      CHECK(!t.samples[k].keyframe);            // ... and holds exactly one keyframe
    // Chrome's tfdt lands a few ticks AFTER the previous fragment's last frame
    // ends (0.2–0.5 ms at 30000/s). Players close such gaps (web/mse.html shows
    // one buffered range); a CMAF check reports them (C1.5).
    if (i > 0) {
      CHECK(f.decode_time >= f.expected_time);
      CHECK(f.decode_time - f.expected_time < 30);  // under 1 ms
    }
  }
}
