// Step C1.8 — writing: the box writer (src/mp4/box_writer.h) and the init
// segment (src/mp4/init_segment.h). Everything written is read back with the
// readers of C1.1–C1.5.

#include <string>
#include <vector>

#include "core/bytes.h"
#include "mp4/box.h"
#include "mp4/box_writer.h"
#include "mp4/cmaf.h"
#include "mp4/init_segment.h"
#include "mp4/sample_table.h"
#include "test.h"
#include "test_data.h"

using namespace wr;
using namespace wr::mp4;

TEST(mp4_box_writer_patches_sizes_when_boxes_close) {
  Bytes out;
  BoxWriter w(out);
  {
    auto moov = w.box("moov");
    {
      auto mvhd = w.full_box("mvhd", 1, 0x000003);
      w.u16(0xabcd);
    }
    {
      auto free_box = w.box("free");  // an empty box: only its header
    }
  }
  CHECK(w.ok());
  CHECK_EQ(to_hex(out.data(), out.size()),
           "0000001e6d6f6f76"      // moov, 30 bytes: itself (8) + mvhd (14) + free (8)
           "0000000e6d766864"      //   mvhd, 14 bytes
           "01000003"              //     version 1, flags 3
           "abcd"                  //     its payload
           "0000000866726565");    //   free, 8 bytes

  Bytes open;
  BoxWriter unbalanced(open);
  auto* leak = new BoxWriter::Scope(unbalanced.box("moov"));  // never closed
  CHECK(!unbalanced.ok());
  delete leak;
  CHECK(unbalanced.ok());
}

// A Baseline SPS and PPS as an encoder emits them (NAL header first, no start code).
// The SPS says 1280x720 (80 x 45 macroblocks, no cropping). Until C1.15a the
// tests told the writer "640x360" for it, and the writer believed them.
static Bytes test_sps() { return from_hex("6742c01e d9005005bb016a020202800000030080 00001e478b1724"); }
static Bytes test_pps() { return from_hex("68ce3c80"); }

TEST(mp4_avcc_is_written_from_the_parameter_sets) {
  Bytes avcc;
  std::string error;
  CHECK(write_avc_config(test_sps(), test_pps(), avcc, &error));
  CHECK_EQ(error, "");
  //                                  ver prof comp lvl  len  #sps
  CHECK_EQ(to_hex(avcc.data(), 6), "01" "42" "c0" "1e" "ff" "e1");  // profile, flags, level = SPS bytes 1–3
  auto back = read_avc_config(avcc.data(), avcc.size());  // the C1.2 reader agrees
  CHECK(back.has_value());
  if (!back) return;
  CHECK_EQ(codec_string(*back), "avc1.42C01E");
  CHECK_EQ(back->length_size, 4);
  CHECK(back->sps.size() == 1 && back->sps[0] == test_sps());
  CHECK(back->pps.size() == 1 && back->pps[0] == test_pps());

  Bytes out;
  CHECK(!write_avc_config(test_pps(), test_pps(), out, &error));  // a PPS where the SPS belongs
  CHECK(error.find("not an SPS") != std::string::npos);
  CHECK(!write_avc_config(from_hex("00000001 6742c01e"), test_pps(), out, &error));  // start code left on
  CHECK(!write_avc_config(test_sps(), test_sps(), out, &error));
  CHECK(error.find("not a PPS") != std::string::npos);
  CHECK(!write_avc_config(from_hex("6764001f"), test_pps(), out, &error));  // header and 3 bytes, nothing to parse
  CHECK(error.find("SPS: ") == 0);
  CHECK(out.empty());  // nothing written on failure
}

// C1.15a: High profiles carry four more bytes in avcC, copied out of the SPS.
// The parameter sets of Track A's test streams tests/data/h264_high_*.h264.
static Bytes high_sps() { return from_hex("6764 0028 acd9 4078 0227 e5c0 4400 0003 0004 0000 0300 f03c 60c6 58"); }
static Bytes high_pps() { return from_hex("68eb e065 2c8b"); }
static Bytes high422_sps() { return from_hex("677a 0028 b6cd 9407 8022 7e27 0110 0000 0300 1000 0003 03c0 f183 1960"); }
static Bytes high422_pps() { return from_hex("68eb e0d4 b22c"); }

TEST(mp4_avcc_of_high_profiles_has_chroma_and_bit_depth) {
  Bytes avcc;
  std::string error;
  CHECK(write_avc_config(high_sps(), high_pps(), avcc, &error));
  CHECK_EQ(error, "");
  // header (6) + SPS (2 + 27) + PPS count, length, PPS (1 + 2 + 6) = 44, then the tail
  CHECK_EQ(avcc.size(), size_t(44 + 4));
  if (avcc.size() < 48) return;
  //                                              111111 01  11111 000  11111 000  no SPS extensions
  CHECK_EQ(to_hex(avcc.data() + 44, 4), "fdf8f800");  // 4:2:0, 8-bit luma, 8-bit chroma
  auto back = read_avc_config(avcc.data(), avcc.size());
  CHECK(back && back->high_fields && back->chroma_format == 1 && back->bit_depth_luma == 8);
  if (back) CHECK_EQ(codec_string(*back), "avc1.640028");

  avcc.clear();
  CHECK(write_avc_config(high422_sps(), high422_pps(), avcc, &error));
  CHECK_EQ(avcc.size(), size_t(6 + 2 + high422_sps().size() + 1 + 2 + high422_pps().size() + 4));
  if (avcc.size() < 4) return;
  CHECK_EQ(to_hex(avcc.data() + avcc.size() - 4, 4), "fefafa00");  // 4:2:2, 10-bit, 10-bit
  back = read_avc_config(avcc.data(), avcc.size());
  CHECK(back && back->chroma_format == 2 && back->bit_depth_luma == 10 && back->bit_depth_chroma == 10);
  if (back) CHECK_EQ(codec_string(*back), "avc1.7A0028");

  // Baseline and Main: no tail; an old High avcC without one still reads.
  avcc.clear();
  CHECK(write_avc_config(test_sps(), test_pps(), avcc));
  CHECK_EQ(avcc.size(), size_t(6 + 2 + test_sps().size() + 1 + 2 + test_pps().size()));
  Bytes old_high;
  CHECK(write_avc_config(high_sps(), high_pps(), old_high));
  old_high.resize(old_high.size() - 4);
  back = read_avc_config(old_high.data(), old_high.size());
  CHECK(back && !back->high_fields && back->chroma_format == 1 && back->bit_depth_luma == 8);
}

// C1.15a: the picture size comes from the SPS — cropping included, whose unit
// depends on the chroma format: 1080 rows are 68 macroblock rows (1088) less 8,
// which 4:2:0 writes as "4 units of 2 rows" and 4:2:2 as "8 units of 1 row".
TEST(mp4_init_segment_takes_the_picture_size_from_the_sps) {
  struct Case {
    Bytes sps, pps;
    int width, height;
  } cases[] = {
      {test_sps(), test_pps(), 1280, 720},
      {from_hex("6742c01ed90141 9f9f0110 00000300 10000003 03c0f162 e480"), from_hex("68cb8112c8"), 320, 180},  // crop 6 units of 2
      {from_hex("674d400deca0a0fd80880000030008000003019078a14cb0"), from_hex("68ebe192c8"), 320, 240},       // Main
      {high_sps(), high_pps(), 1920, 1080},
      {high422_sps(), high422_pps(), 1920, 1080},
  };
  for (const Case& k : cases) {
    VideoTrackConfig c;
    c.sps = k.sps;
    c.pps = k.pps;
    Bytes init;
    std::string error;
    CHECK(write_init_segment(c, init, &error));
    CHECK_EQ(error, "");
    auto tracks = read_tracks(init.data(), init.size(), &error);
    CHECK(tracks && tracks->size() == 1);
    if (!tracks || tracks->size() != 1) continue;
    CHECK_EQ(int((*tracks)[0].width), k.width);
    CHECK_EQ(int((*tracks)[0].height), k.height);
    auto report = check_cmaf(init.data(), init.size(), &error);
    CHECK(report && report->failures() == 0);
  }
}

static VideoTrackConfig test_config() {
  VideoTrackConfig c;  // width and height 0: from the SPS
  c.sps = test_sps();
  c.pps = test_pps();
  return c;
}

TEST(mp4_init_segment_reads_back_and_follows_cmaf) {
  Bytes init;
  std::string error;
  CHECK(write_init_segment(test_config(), init, &error));
  CHECK_EQ(error, "");

  // The tree, by path, with the sizes the fixed boxes must have.
  std::string paths;
  std::vector<uint32_t> path;
  CHECK(walk(init.data(), init.size(), [&](const Box& b) {
    path.resize(size_t(b.depth));
    path.push_back(b.type);
    if (b.type == fourcc("mvhd")) CHECK_EQ(b.size, uint64_t(108));
    if (b.type == fourcc("tkhd")) CHECK_EQ(b.size, uint64_t(92));
    if (b.type == fourcc("mdhd")) CHECK_EQ(b.size, uint64_t(32));
    if (b.type == fourcc("trex")) CHECK_EQ(b.size, uint64_t(32));
    if (b.type == fourcc("avcC") || b.type == fourcc("trex") || b.type == fourcc("ftyp")) {
      for (uint32_t t : path) paths += "/" + fourcc_text(t);
      paths += " ";
    }
  }));
  CHECK_EQ(paths, "/ftyp /moov/trak/mdia/minf/stbl/stsd/avc1/avcC /moov/mvex/trex ");

  // Our reader gets back what we put in.
  auto tracks = read_tracks(init.data(), init.size(), &error);
  CHECK_EQ(error, "");
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->size() != 1) return;
  const Track& t = (*tracks)[0];
  CHECK_EQ(t.id, 1u);
  CHECK_EQ(t.handler, fourcc("vide"));
  CHECK_EQ(t.timescale, 90000u);
  CHECK_EQ(t.codec, fourcc("avc1"));
  CHECK_EQ(t.width, 1280);  // what the SPS says
  CHECK_EQ(t.height, 720);
  CHECK(t.avc && t.avc->sps[0] == test_sps() && t.avc->pps[0] == test_pps());
  CHECK(t.samples.empty());

  // And every CMAF rule for a header holds — including the brand Chrome, Akamai and Apple lack.
  auto report = check_cmaf(init.data(), init.size(), &error);
  CHECK(report.has_value());
  if (!report) return;
  CHECK_EQ(report->failures(), size_t(0));
  CHECK(report->find("brand")->detail.find("cmfc") != std::string::npos);
}

TEST(mp4_init_segment_rejects_a_config_it_cannot_write) {
  Bytes out;
  std::string error;
  VideoTrackConfig c = test_config();
  c.width = 640;  // a size given by the caller is a check against the SPS
  c.height = 360;
  CHECK(!write_init_segment(c, out, &error));
  CHECK_EQ(error, "picture size 640x360 given, but the SPS says 1280x720");
  c.width = 1280;
  c.height = 720;
  CHECK(write_init_segment(c, out, &error));
  out.clear();
  c = test_config();
  c.timescale = 0;
  CHECK(!write_init_segment(c, out, &error));
  c = test_config();
  c.track_id = 0;
  CHECK(!write_init_segment(c, out, &error));
  c = test_config();
  c.sps.clear();
  CHECK(!write_init_segment(c, out, &error));
  CHECK(out.empty());
}

// The real test: OUR header in front of CHROME's fragments. The frames were
// encoded for Chrome's header, so they only read back the same if ours says
// the same thing.
TEST(mp4_our_init_segment_fits_chromes_fragments) {
  std::string file = test_data("chrome_6_fragments.mp4");
  const uint8_t* data = reinterpret_cast<const uint8_t*>(file.data());
  auto original = read_tracks(data, file.size());
  CHECK(original && original->size() == 1);
  if (!original || original->size() != 1) return;
  const Track& o = (*original)[0];

  VideoTrackConfig c;
  c.track_id = o.id;
  c.timescale = o.timescale;  // 30000: the fragments' tfdt and durations count in it
  c.width = o.width;
  c.height = o.height;
  c.sps = o.avc->sps[0];
  c.pps = o.avc->pps[0];
  Bytes combined;
  std::string error;
  CHECK(write_init_segment(c, combined, &error));
  size_t ours = combined.size();
  size_t theirs = size_t(o.fragments[0].moof_offset);  // Chrome's header ends where its first moof starts
  combined.insert(combined.end(), data + theirs, data + file.size());

  auto tracks = read_tracks(combined.data(), combined.size(), &error);
  CHECK_EQ(error, "");
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->size() != 1) return;
  const Track& t = (*tracks)[0];
  CHECK_EQ(codec_string(*t.avc), codec_string(*o.avc));
  CHECK_EQ(t.samples.size(), o.samples.size());  // 180
  if (t.samples.size() != o.samples.size()) return;
  bool same = true;
  for (size_t i = 0; i < t.samples.size(); i++) {
    const Sample& a = t.samples[i];
    const Sample& b = o.samples[i];
    // Same frames, same times; every offset moved by the difference of the two headers.
    if (a.size != b.size || a.decode_time != b.decode_time || a.duration != b.duration || a.keyframe != b.keyframe ||
        a.offset + theirs != b.offset + ours)
      same = false;
  }
  CHECK(same);

  // With our header the brand rule passes; what remains is Chrome's own timeline gaps.
  auto report = check_cmaf(combined.data(), combined.size(), &error);
  CHECK(report.has_value());
  if (!report) return;
  CHECK_EQ(report->failures(), size_t(1));
  CHECK(report->find("brand")->verdict == Verdict::pass);
  CHECK(report->find("continuous")->verdict == Verdict::fail);
}

// ---------------------------------------------------------------------------
// Step C1.9 — from the encoder's frames to moof + mdat
// ---------------------------------------------------------------------------
#include "mp4/fragment_writer.h"

TEST(mp4_annex_b_is_cut_at_start_codes) {
  // junk, then: 4-byte start code + SPS, 3-byte start code + PPS, 4-byte + IDR, padding zeros
  Bytes stream = from_hex("ff 00000001 6742c01e  000001 68ce3c80  00000001 65b80004 0000");
  auto nals = split_annex_b(stream.data(), stream.size());
  CHECK_EQ(nals.size(), size_t(3));
  if (nals.size() != 3) return;
  CHECK_EQ(int(nals[0].type()), 7);
  CHECK_EQ(to_hex(nals[0].data, nals[0].size), "6742c01e");
  CHECK_EQ(to_hex(nals[1].data, nals[1].size), "68ce3c80");  // the 00 before the next 00 00 01 is not its last byte
  CHECK_EQ(to_hex(nals[2].data, nals[2].size), "65b80004");  // trailing zeros are padding
  CHECK(split_annex_b(stream.data(), 3).empty());            // no start code yet
  CHECK(split_annex_b(nullptr, 0).empty());
}

TEST(mp4_frame_from_the_encoder_becomes_a_sample) {
  // A keyframe as an encoder sends it: SPS, PPS, SEI, IDR — with start codes.
  Bytes frame = from_hex("00000001"), rest = from_hex("00000001 68ce3c80  00000001 0605ff  00000001 65b80004");
  const Bytes sps = test_sps();  // a whole SPS: since C1.15a the writer parses it
  frame.insert(frame.end(), sps.begin(), sps.end());
  frame.insert(frame.end(), rest.begin(), rest.end());
  Bytes sample;
  FrameNals found;
  CHECK(annex_b_to_sample(frame.data(), frame.size(), sample, &found));
  CHECK_EQ(to_hex(sample.data(), sample.size()),
           "00000003" "0605ff"       // SEI behind its length
           "00000004" "65b80004");   // IDR behind its length — and no SPS, no PPS
  CHECK(found.keyframe && found.picture);
  CHECK(found.sps == test_sps());  // handed back for the init segment
  CHECK_EQ(to_hex(found.pps.data(), found.pps.size()), "68ce3c80");

  // There and back: with avcC built from what was found, mp4_extract's direction gives the frame again.
  Bytes avcc, annex_b;
  CHECK(write_avc_config(found.sps, found.pps, avcc));
  auto config = read_avc_config(avcc.data(), avcc.size());
  CHECK(config && append_annex_b(*config, sample.data(), sample.size(), true, annex_b));
  CHECK(annex_b == frame);

  Bytes p = from_hex("00000001 41e10204"), out;
  FrameNals plain;
  CHECK(annex_b_to_sample(p.data(), p.size(), out, &plain));
  CHECK(!plain.keyframe && plain.picture && plain.sps.empty());
  CHECK(!annex_b_to_sample(p.data(), 2, out));  // nothing in it
}

// What the reader says about a file made of our init segment and `media`.
static std::optional<Track> read_ours(const Bytes& media, Bytes* file = nullptr) {
  Bytes all;
  if (!write_init_segment(test_config(), all)) return std::nullopt;
  all.insert(all.end(), media.begin(), media.end());
  if (file) *file = all;
  std::string error;
  auto tracks = read_tracks(all.data(), all.size(), &error);
  if (!tracks || tracks->size() != 1) {
    std::printf("      read_tracks: %s\n", error.c_str());
    return std::nullopt;
  }
  return (*tracks)[0];
}
// The flags of the first trun in `media`.
static uint32_t trun_flags(const Bytes& media) {
  uint32_t flags = 0xffffffff;
  walk(media.data(), media.size(), [&](const Box& b) {
    if (b.type == fourcc("trun") && flags == 0xffffffff) flags = b.flags;
  });
  return flags;
}

TEST(mp4_fragment_writer_writes_what_chrome_writes) {
  // A keyframe and three P frames with capture times that are not evenly spaced.
  FragmentWriter w(1);
  const Bytes frames[] = {from_hex("00000002 65aa"), from_hex("00000001 41"), from_hex("00000003 41bbcc"), from_hex("00000001 41")};
  const uint64_t times[] = {9000, 12010, 14990, 18000};
  for (size_t i = 0; i < 4; i++) CHECK(w.add(frames[i].data(), frames[i].size(), times[i], i == 0));
  CHECK_EQ(w.frames(), size_t(4));
  Bytes media;
  std::string error;
  CHECK(w.finish(7, 21000, media, &error));  // the next fragment's first frame is at 21000
  CHECK_EQ(error, "");
  CHECK(w.empty());  // ready for the next fragment

  Bytes file;
  auto t = read_ours(media, &file);
  CHECK(t.has_value());
  if (!t) return;
  CHECK_EQ(t->fragments.size(), size_t(1));
  CHECK_EQ(t->samples.size(), size_t(4));
  if (t->fragments.size() != 1 || t->samples.size() != 4) return;
  const Fragment& f = t->fragments[0];
  CHECK_EQ(f.sequence, 7u);
  CHECK(f.has_tfdt);
  CHECK_EQ(f.decode_time, uint64_t(9000));  // tfdt = the first frame's time
  // The same choices as Chrome's fragment (C1.3): tfhd 0x020020, trun 0x305.
  CHECK_EQ(f.tfhd_flags, kTfhdDefaultBaseIsMoof | kTfhdDefaultFlags);
  CHECK_EQ(trun_flags(media), kTrunDataOffset | kTrunFirstSampleFlags | kTrunDuration | kTrunSize);

  const uint32_t durations[] = {3010, 2980, 3010, 3000};  // each frame lasts until the next; the last until 21000
  std::string keys;
  for (size_t i = 0; i < 4; i++) {
    const Sample& s = t->samples[i];
    CHECK_EQ(s.decode_time, times[i]);
    CHECK_EQ(s.duration, durations[i]);
    CHECK_EQ(s.size, uint32_t(frames[i].size()));
    CHECK(Bytes(file.begin() + long(s.offset), file.begin() + long(s.offset + s.size)) == frames[i]);  // the data offset is right
    keys += s.keyframe ? "K" : ".";
  }
  CHECK_EQ(keys, "K...");
}

TEST(mp4_fragment_writer_uses_defaults_where_frames_agree) {
  const Bytes frame = from_hex("00000001 41");
  auto build = [&](std::initializer_list<bool> keyframes, uint64_t step, Bytes& media) {
    FragmentWriter w(1);
    uint64_t time = 0;
    for (bool key : keyframes) {
      w.add(frame.data(), frame.size(), time, key);
      time += step;
    }
    return w.finish(1, time, media);
  };

  // All frames last 3000 ticks: the duration becomes ONE default in tfhd, the column disappears.
  Bytes even;
  CHECK(build({true, false, false, false}, 3000, even));
  auto t = read_ours(even);
  CHECK(t && t->fragments[0].tfhd_flags == (kTfhdDefaultBaseIsMoof | kTfhdDefaultDuration | kTfhdDefaultFlags));
  CHECK_EQ(trun_flags(even), kTrunDataOffset | kTrunFirstSampleFlags | kTrunSize);
  if (t) CHECK(t->samples.size() == 4 && t->samples[3].duration == 3000 && t->samples[3].decode_time == 9000);

  // No keyframe at all — a later chunk of a fragment: every frame takes the default "P frame".
  Bytes chunk;
  CHECK(build({false, false, false}, 3000, chunk));
  CHECK_EQ(trun_flags(chunk), kTrunDataOffset | kTrunSize);
  t = read_ours(chunk);
  if (t) CHECK(!t->samples[0].keyframe && !t->samples[2].keyframe);

  // A keyframe in the middle: a default cannot say that, so the flags get their own column.
  Bytes mixed;
  CHECK(build({true, false, true, false}, 3000, mixed));
  CHECK_EQ(trun_flags(mixed), kTrunDataOffset | kTrunSize | kTrunFlags);
  t = read_ours(mixed);
  std::string keys;
  if (t)
    for (const Sample& s : t->samples) keys += s.keyframe ? "K" : ".";
  CHECK_EQ(keys, "K.K.");
  CHECK(even.size() < mixed.size());  // 4 bytes per frame saved by the default
}

TEST(mp4_fragment_writer_rejects_times_that_do_not_advance) {
  const Bytes frame = from_hex("00000001 41");
  FragmentWriter w(1);
  Bytes out;
  std::string error;
  CHECK(!w.finish(1, 100, out, &error));
  CHECK_EQ(error, "a fragment needs at least one frame");
  CHECK(w.add(frame.data(), frame.size(), 3000, true));
  CHECK(!w.add(frame.data(), frame.size(), 3000, false, &error));  // the same time twice
  CHECK(error.find("does not come after 3000") != std::string::npos);
  CHECK(!w.add(frame.data(), 0, 6000, false, &error));
  CHECK(!w.finish(1, 3000, out, &error));  // the fragment would end where its last frame starts
  CHECK(error.find("end time 3000") != std::string::npos);
  CHECK(out.empty());
  CHECK(w.finish(1, 6000, out));
}

// Chrome's frames and Chrome's capture times, with every box written by us.
// Chrome's own file breaks the CMAF timeline rule at all 5 joins (C1.5); ours cannot.
TEST(mp4_chromes_recording_rewritten_by_us_is_a_cmaf_track) {
  std::string file = test_data("chrome_6_fragments.mp4");
  const uint8_t* data = reinterpret_cast<const uint8_t*>(file.data());
  auto original = read_tracks(data, file.size());
  CHECK(original && original->size() == 1);
  if (!original || original->size() != 1) return;
  const Track& o = (*original)[0];

  VideoTrackConfig c;
  c.timescale = o.timescale;
  c.width = o.width;
  c.height = o.height;
  c.sps = o.avc->sps[0];
  c.pps = o.avc->pps[0];
  Bytes ours;
  std::string error;
  CHECK(write_init_segment(c, ours, &error));

  FragmentWriter w(c.track_id);
  uint32_t sequence = 0;
  for (size_t i = 0; i < o.samples.size(); i++) {
    const Sample& s = o.samples[i];
    // Through the encoder's format and back, as the recorder will get it: Annex B in, sample out.
    Bytes annex_b, sample;
    FrameNals found;
    CHECK(append_annex_b(*o.avc, data + s.offset, s.size, s.keyframe, annex_b));
    CHECK(annex_b_to_sample(annex_b.data(), annex_b.size(), sample, &found));
    if (found.keyframe != s.keyframe) CHECK(false);
    if (found.keyframe && !w.empty()) CHECK(w.finish(++sequence, s.decode_time, ours, &error));  // a keyframe starts a fragment
    CHECK(w.add(sample.data(), sample.size(), s.decode_time, found.keyframe, &error));
  }
  CHECK(w.finish(++sequence, o.samples.back().decode_time + o.samples.back().duration, ours, &error));
  CHECK_EQ(error, "");
  CHECK_EQ(sequence, 6u);

  auto tracks = read_tracks(ours.data(), ours.size(), &error);
  CHECK_EQ(error, "");
  CHECK(tracks && tracks->size() == 1 && (*tracks)[0].samples.size() == o.samples.size());
  if (!tracks || tracks->size() != 1 || (*tracks)[0].samples.size() != o.samples.size()) return;
  const Track& t = (*tracks)[0];
  bool same = true;
  for (size_t i = 0; i < t.samples.size(); i++) {
    const Sample& a = t.samples[i];
    const Sample& b = o.samples[i];
    // The same frame bytes, at the same capture time, with the same keyframe mark.
    if (a.size != b.size || a.decode_time != b.decode_time || a.keyframe != b.keyframe ||
        !std::equal(ours.begin() + long(a.offset), ours.begin() + long(a.offset + a.size), data + b.offset))
      same = false;
  }
  CHECK(same);

  auto report = check_cmaf(ours.data(), ours.size(), &error);
  CHECK(report.has_value());
  if (!report) return;
  CHECK_EQ(report->failures(), size_t(0));  // Chrome's file: 2
  CHECK_EQ(report->fragments, size_t(6));
  CHECK(report->find("continuous")->detail == "all 5");
  CHECK(ours.size() < file.size());  // and it is smaller
}

// ---------------------------------------------------------------------------
// Step C1.15c — btrt and avc3 in the CMAF header; parameter sets in the samples.
// ---------------------------------------------------------------------------

TEST(mp4_init_segment_states_the_bitrate_in_btrt) {
  VideoTrackConfig c = test_config();
  c.max_bitrate = 2500000;
  c.avg_bitrate = 2000000;
  Bytes init;
  std::string error;
  CHECK(write_init_segment(c, init, &error));
  // btrt follows avcC in the sample entry: buffer size (0: not stated), maximum, average.
  std::string btrt, order;
  CHECK(walk(init.data(), init.size(), [&](const Box& b) {
    if (b.depth == 7) order += fourcc_text(b.type) + " ";  // the children of avc1
    if (b.type == fourcc("btrt")) btrt = to_hex(init.data() + b.offset, size_t(b.size));
  }));
  CHECK_EQ(order, "avcC btrt ");
  CHECK_EQ(btrt, "00000014" "62747274" "00000000" "002625a0" "001e8480");
  auto report = check_cmaf(init.data(), init.size(), &error);
  CHECK(report && report->failures() == 0);

  // Unknown bitrates: no box of zeros (GPAC and ffmpeg leave it out too).
  Bytes none;
  CHECK(write_init_segment(test_config(), none));
  CHECK_EQ(none.size(), init.size() - 20);
  c.avg_bitrate = 3000000;  // above the maximum
  CHECK(!write_init_segment(c, init, &error));
  CHECK(error.find("above the maximum") != std::string::npos);
}

TEST(mp4_avc3_entry_lets_parameter_sets_travel_in_the_stream) {
  VideoTrackConfig c = test_config();
  c.avc3 = true;
  Bytes init;
  std::string error;
  CHECK(write_init_segment(c, init, &error));
  auto tracks = read_tracks(init.data(), init.size(), &error);
  CHECK(tracks && tracks->size() == 1);
  if (!tracks || tracks->empty()) return;
  const Track& t = (*tracks)[0];
  CHECK_EQ(t.codec, fourcc("avc3"));
  CHECK(t.avc && t.avc->sps[0] == test_sps());  // avcC stays: a player starts from it
  CHECK_EQ(codec_string(*t.avc, true), "avc3.42C01E");
  CHECK_EQ(codec_string(*t.avc), "avc1.42C01E");
  auto report = check_cmaf(init.data(), init.size(), &error);
  CHECK(report && report->failures() == 0);

  // The encoder's keyframe keeps its own SPS and PPS when asked to.
  Bytes frame = from_hex("00000001"), rest = from_hex("00000001 68ce3c80  00000001 65b80004");
  const Bytes sps = test_sps();
  frame.insert(frame.end(), sps.begin(), sps.end());
  frame.insert(frame.end(), rest.begin(), rest.end());
  Bytes kept;
  CHECK(annex_b_to_sample(frame.data(), frame.size(), kept, nullptr, true));
  CHECK_EQ(kept.size(), 4 + sps.size() + 8 + 8);
  CHECK_EQ(kept[4] & 0x1f, 7);  // the SPS first, behind its length

  // A keyframe that came without them gets the track's put in front; one with them stays as it is.
  Bytes idr = from_hex("00000004 65b80004"), out;
  CHECK(prepend_parameter_sets(test_sps(), test_pps(), idr.data(), idr.size(), out));
  CHECK_EQ(out.size(), 4 + sps.size() + 4 + 4 + idr.size());
  CHECK_EQ(to_hex(out.data(), 4), "000000" + to_hex(std::vector<uint8_t>{uint8_t(sps.size())}.data(), 1));
  CHECK_EQ(to_hex(out.data() + out.size() - 16, 16), "0000000468ce3c800000000465b80004");
  CHECK(prepend_parameter_sets(test_sps(), test_pps(), kept.data(), kept.size(), out));
  CHECK(out == kept);
  CHECK(!prepend_parameter_sets(test_sps(), test_pps(), idr.data(), idr.size() - 1, out));  // lengths do not fit
}
