// Step C1.2 — H.264 in MP4 (src/mp4/avc.h) and the classic sample tables
// (src/mp4/sample_table.h).
//
// tests/data/classic_small.mp4: the first 2 s of "Big Buck Bunny"
// (© Blender Foundation, CC BY 3.0, peach.blender.org), re-encoded by macOS
// `avconvert -p PresetLowQuality`: 224x128, 15 fps, H.264 Baseline, 37 kB.

#include <string>
#include <vector>

#include "core/bytes.h"
#include "mp4/avc.h"
#include "mp4/box.h"
#include "mp4/sample_table.h"
#include "test.h"
#include "test_data.h"

using namespace wr;

// ---------------------------------------------------------------------------
// Building boxes by hand, for files the tests control byte by byte.
// ---------------------------------------------------------------------------
static Bytes box(const char (&type)[5], const Bytes& payload) {
  ByteWriter w;
  w.u32(uint32_t(8 + payload.size()));
  w.u32(mp4::fourcc(type));
  w.bytes(payload.data(), payload.size());
  return w.buffer();
}
static Bytes full_box(const char (&type)[5], uint8_t version, const Bytes& payload) {
  Bytes p = {version, 0, 0, 0};  // version + flags (flags 0)
  p.insert(p.end(), payload.begin(), payload.end());
  return box(type, p);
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

// A one-track file made of tables we choose. Five samples of 10, 3, 4, 5, 6
// bytes in two chunks; the mdat comes FIRST so its offsets are easy to know:
//
//   offset 0   mdat header (8 bytes)
//          8   chunk 1: sample 1 (10 bytes), sample 2 (3)
//         21   7 bytes nobody points at (chunks need not touch)
//         28   chunk 2: sample 3 (4), sample 4 (5), sample 5 (6)
//         43   moov
struct Tables {
  Bytes stts = full_box("stts", 0, u32s({2, 2, 3000, 3, 1500}));        // 2 x 3000 ticks, then 3 x 1500
  Bytes ctts = full_box("ctts", 1, u32s({3, 1, 6000, 1, uint32_t(-3000), 3, 0}));  // v1: signed offsets
  Bytes stss;                                                           // none: all are keyframes
  Bytes stsc = full_box("stsc", 0, u32s({2, 1, 2, 1, 2, 3, 1}));        // chunk 1: 2 samples, from chunk 2: 3
  Bytes stsz = full_box("stsz", 0, u32s({0, 5, 10, 3, 4, 5, 6}));       // sizes differ: one row each
  Bytes chunks = full_box("co64", 0, cat({u32s({2}), u32s({0, 8}), u32s({0, 28})}));  // 64-bit offsets

  Bytes build() const {
    Bytes mdat = box("mdat", Bytes(35, 0xaa));
    Bytes tkhd = full_box("tkhd", 0, u32s({0, 0, 7, 0, 0}));            // times, track_ID 7, ...
    Bytes mdhd = full_box("mdhd", 0, u32s({0, 0, 90000, 12000, 0}));    // timescale 90000
    Bytes hdlr = full_box("hdlr", 0, cat({u32s({0, mp4::fourcc("vide"), 0, 0, 0}), Bytes{0}}));
    Bytes stbl = box("stbl", cat({stts, ctts, stss, stsc, stsz, chunks}));
    Bytes trak = box("trak", cat({tkhd, box("mdia", cat({mdhd, hdlr, box("minf", stbl)}))}));
    return cat({mdat, box("moov", trak)});
  }
};

static std::optional<std::vector<mp4::Track>> read(const Bytes& file, std::string* error = nullptr) {
  return mp4::read_tracks(file.data(), file.size(), error);
}

// ---------------------------------------------------------------------------
// avcC and length-prefixed samples
// ---------------------------------------------------------------------------
TEST(mp4_avcc_holds_profile_level_and_parameter_sets) {
  //                       ver prof comp lvl  len  #sps  len  SPS        #pps len  PPS
  Bytes avcc = from_hex("01  42   c0   1e   ff   e1    0004 67420c1e  01   0002 68ce");
  auto c = mp4::read_avc_config(avcc.data(), avcc.size());
  CHECK(c.has_value());
  if (!c) return;
  CHECK_EQ(c->profile, 66);       // Baseline
  CHECK_EQ(c->compatibility, 0xc0);
  CHECK_EQ(c->level, 30);         // level 3.0
  CHECK_EQ(c->length_size, 4);    // 0xff: low two bits 11 -> 3 + 1
  CHECK_EQ(c->sps.size(), size_t(1));
  CHECK_EQ(to_hex(c->sps[0].data(), c->sps[0].size()), "67420c1e");
  CHECK_EQ(to_hex(c->pps[0].data(), c->pps[0].size()), "68ce");
  CHECK_EQ(mp4::codec_string(*c), "avc1.42C01E");  // what HLS and DASH write as CODECS
}

TEST(mp4_avcc_rejects_what_it_cannot_use) {
  std::string error;
  Bytes two_byte = from_hex("01 42c01e fd e1 0004 67420c1e 01 0002 68ce");
  auto c = mp4::read_avc_config(two_byte.data(), two_byte.size());
  CHECK(c && c->length_size == 2);  // 2-byte lengths are legal

  Bytes three_byte = from_hex("01 42c01e fe e1 0004 67420c1e 01 0002 68ce");
  CHECK(!mp4::read_avc_config(three_byte.data(), three_byte.size(), &error));
  CHECK(error.find("length size 3") != std::string::npos);

  Bytes version2 = from_hex("02 42c01e ff e1 0004 67420c1e 01 0002 68ce");
  CHECK(!mp4::read_avc_config(version2.data(), version2.size()));

  Bytes cut = from_hex("01 42c01e ff e1 0004 6742");  // SPS says 4 bytes, 2 follow
  CHECK(!mp4::read_avc_config(cut.data(), cut.size(), &error));
  CHECK(error.find("SPS") != std::string::npos);

  Bytes no_pps = from_hex("01 42c01e ff e1 0004 67420c1e 00");
  CHECK(!mp4::read_avc_config(no_pps.data(), no_pps.size()));
}

TEST(mp4_sample_lengths_become_start_codes) {
  Bytes avcc = from_hex("01 42c01e ff e1 0004 67420c1e 01 0002 68ce");
  auto c = mp4::read_avc_config(avcc.data(), avcc.size());
  CHECK(c.has_value());
  if (!c) return;

  // One frame: an SEI (2 bytes) and an IDR slice (3 bytes), each behind a 4-byte length.
  Bytes sample = from_hex("00000002 0605  00000003 650102");
  Bytes out;
  std::vector<uint8_t> types;
  CHECK(mp4::append_annex_b(*c, sample.data(), sample.size(), true, out, &types));
  CHECK_EQ(to_hex(out.data(), out.size()),
           "0000000167420c1e"   // SPS  } from avcC, because this frame starts a picture sequence
           "0000000168ce"       // PPS  }
           "000000010605"       // SEI
           "00000001650102");   // IDR slice
  CHECK_EQ(types.size(), size_t(4));
  CHECK_EQ(int(types[3]), 5);   // 0x65 & 0x1f = 5: IDR

  Bytes again;  // without parameter sets: only the frame's own units
  CHECK(mp4::append_annex_b(*c, sample.data(), sample.size(), false, again));
  CHECK_EQ(again.size(), sample.size());  // 4-byte lengths -> 4-byte start codes: same size

  Bytes zero = from_hex("00000000 0605");
  Bytes over = from_hex("00000009 0605");
  Bytes leftover = from_hex("00000002 0605 0000");
  CHECK(!mp4::append_annex_b(*c, zero.data(), zero.size(), false, out));
  CHECK(!mp4::append_annex_b(*c, over.data(), over.size(), false, out));
  CHECK(!mp4::append_annex_b(*c, leftover.data(), leftover.size(), false, out));
}

// ---------------------------------------------------------------------------
// Sample tables, hand-made
// ---------------------------------------------------------------------------
TEST(mp4_tables_give_every_sample_its_place_and_time) {
  std::string error;
  auto tracks = read(Tables().build(), &error);
  CHECK_EQ(error, "");
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->empty()) return;
  const mp4::Track& t = (*tracks)[0];
  CHECK_EQ(t.id, 7u);
  CHECK_EQ(t.handler, mp4::fourcc("vide"));
  CHECK_EQ(t.timescale, 90000u);
  CHECK_EQ(t.samples.size(), size_t(5));
  if (t.samples.size() != 5) return;

  // stsc + co64 + stsz: chunk offset plus the sizes before the sample in its chunk.
  const uint64_t offsets[] = {8, 18, 28, 32, 37};
  const uint32_t chunks[] = {1, 1, 2, 2, 2};
  // stts: 2 x 3000, then 3 x 1500.
  const uint64_t decode[] = {0, 3000, 6000, 7500, 9000};
  // ctts v1: +6000, then -3000 (signed!), then 0 x 3.
  const int64_t display[] = {6000, -3000, 0, 0, 0};
  for (size_t i = 0; i < 5; i++) {
    CHECK_EQ(t.samples[i].offset, offsets[i]);
    CHECK_EQ(t.samples[i].chunk, chunks[i]);
    CHECK_EQ(t.samples[i].decode_time, decode[i]);
    CHECK_EQ(t.samples[i].display_offset, display[i]);
    CHECK(t.samples[i].keyframe);  // no stss: every sample is a keyframe
  }
}

TEST(mp4_stss_marks_keyframes_and_stco_is_32_bit) {
  Tables tables;
  tables.stss = full_box("stss", 0, u32s({2, 1, 4}));  // samples 1 and 4
  tables.chunks = full_box("stco", 0, u32s({2, 8, 28}));
  auto tracks = read(tables.build());
  CHECK(tracks && (*tracks)[0].samples.size() == 5);
  if (!tracks || (*tracks)[0].samples.size() != 5) return;
  std::string keys;
  for (const mp4::Sample& s : (*tracks)[0].samples) keys += s.keyframe ? "K" : ".";
  CHECK_EQ(keys, "K..K.");
  CHECK_EQ((*tracks)[0].samples[4].offset, uint64_t(37));
}

TEST(mp4_tables_that_disagree_are_rejected) {
  auto rejected = [](const Tables& tables, const char* expect) {
    std::string error;
    bool failed = !read(tables.build(), &error);
    bool matches = error.find(expect) != std::string::npos;
    if (!failed || !matches) std::printf("      expected \"%s\", got \"%s\"\n", expect, error.c_str());
    return failed && matches;
  };
  Tables t;

  t = Tables();  // stts describes only 4 of the 5 samples
  t.stts = full_box("stts", 0, u32s({1, 4, 3000}));
  CHECK(rejected(t, "stts covers 4 of 5"));

  t = Tables();  // keyframe number 6 of 5
  t.stss = full_box("stss", 0, u32s({1, 6}));
  CHECK(rejected(t, "stss names sample 6"));

  t = Tables();  // the second chunk points past the end of the file
  t.chunks = full_box("stco", 0, u32s({2, 8, 100000}));
  CHECK(rejected(t, "outside the file"));

  t = Tables();  // chunks hold 2 + 3 + 3 = 8 > 5 samples
  t.chunks = full_box("stco", 0, u32s({3, 8, 28, 28}));
  CHECK(rejected(t, "more samples than stsz"));

  t = Tables();  // stsc rows must go up
  t.stsc = full_box("stsc", 0, u32s({2, 2, 3, 1, 1, 2, 1}));
  CHECK(rejected(t, "out of order"));

  t = Tables();  // the count says 1000 rows; 2 are there
  t.stts = full_box("stts", 0, u32s({1000, 2, 3000, 3, 1500}));
  CHECK(rejected(t, "stts missing or malformed"));

  t = Tables();  // "4 billion samples of 1000 bytes each": must not allocate them
  t.stsz = full_box("stsz", 0, u32s({1000, 0xffffffff}));
  CHECK(rejected(t, "larger than the file"));
}

// ---------------------------------------------------------------------------
// Real files
// ---------------------------------------------------------------------------
TEST(mp4_classic_file_tables_locate_every_frame) {
  std::string file = test_data("classic_small.mp4");
  CHECK_EQ(file.size(), size_t(37614));
  const uint8_t* data = reinterpret_cast<const uint8_t*>(file.data());
  std::string error;
  auto tracks = mp4::read_tracks(data, file.size(), &error);
  CHECK_EQ(error, "");
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->empty()) return;
  const mp4::Track& t = (*tracks)[0];

  CHECK_EQ(t.codec, mp4::fourcc("avc1"));
  CHECK_EQ(t.width, 224);
  CHECK_EQ(t.height, 128);
  CHECK_EQ(t.timescale, 600u);  // QuickTime's classic clock: 600 divides by 24, 25 and 30
  CHECK(t.avc.has_value());
  if (!t.avc) return;
  CHECK_EQ(mp4::codec_string(*t.avc), "avc1.42000B");  // Baseline, like the P4's encoder
  CHECK_EQ(t.samples.size(), size_t(30));
  if (t.samples.size() != 30) return;

  // 15 fps at 600 ticks/s: every frame lasts 40 ticks.
  CHECK_EQ(t.samples[29].decode_time, uint64_t(29 * 40));
  // Two chunks of 15 frames; keyframes exactly at their starts.
  CHECK_EQ(t.samples[0].offset, uint64_t(916));  // mdat at 900 has a 16-byte header (64-bit size)
  CHECK_EQ(t.samples[15].chunk, 2u);
  CHECK_EQ(t.samples[15].offset, uint64_t(18684));
  std::string keys;
  uint64_t total = 0;
  bool back_to_back = true, no_b_frames = true;
  for (size_t i = 0; i < 30; i++) {
    const mp4::Sample& s = t.samples[i];
    keys += s.keyframe ? "K" : ".";
    total += s.size;
    if (i + 1 < 30 && s.offset + s.size != t.samples[i + 1].offset) back_to_back = false;
    if (s.display_offset != 0) no_b_frames = false;
  }
  CHECK_EQ(keys, "K..............K..............");
  CHECK(back_to_back);         // the chunks happen to touch: the samples fill the mdat without gaps
  CHECK_EQ(total, uint64_t(36698));  // = the mdat payload
  CHECK(no_b_frames);          // no ctts box

  // Cut out as Annex B: every frame's NAL lengths fill it exactly, and each
  // keyframe gets SPS + PPS in front.
  Bytes h264;
  std::vector<uint8_t> first;
  for (size_t i = 0; i < 30; i++) {
    const mp4::Sample& s = t.samples[i];
    CHECK(mp4::append_annex_b(*t.avc, data + s.offset, s.size, s.keyframe, h264, i == 0 ? &first : nullptr));
  }
  CHECK_EQ(h264.size(), size_t(36698 + 2 * (4 + 13 + 4 + 4)));  // + SPS and PPS with start codes, twice
  CHECK_EQ(first.size(), size_t(4));  // SPS PPS SEI IDR
  if (first.size() == 4) CHECK_EQ(int(first[3]), 5);
}

TEST(mp4_fragmented_file_moov_has_the_codec_but_no_table_rows) {
  std::string file = test_data("chrome_fragmented.mp4");
  auto tracks = mp4::read_tracks(reinterpret_cast<const uint8_t*>(file.data()), file.size());
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->empty()) return;
  const mp4::Track& t = (*tracks)[0];
  CHECK_EQ(t.width, 160);
  CHECK_EQ(t.height, 120);
  CHECK_EQ(t.timescale, 30000u);
  CHECK(t.avc && mp4::codec_string(*t.avc) == "avc1.42C00C");  // Constrained Baseline, level 1.2
  // moov's tables are empty: every frame comes from the moof (test_mp4_fragments.cpp).
  bool all_from_fragments = !t.samples.empty();
  for (const mp4::Sample& s : t.samples)
    if (s.fragment == 0) all_from_fragments = false;
  CHECK(all_from_fragments);
}
