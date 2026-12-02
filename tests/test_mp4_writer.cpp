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
  CHECK(!write_avc_config(from_hex("6764001f acd9"), test_pps(), out, &error));  // High profile
  CHECK(error.find("needs the SPS parser") != std::string::npos);
  CHECK(out.empty());  // nothing written on failure
}

static VideoTrackConfig test_config() {
  VideoTrackConfig c;
  c.width = 640;
  c.height = 360;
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
  CHECK_EQ(t.width, 640);
  CHECK_EQ(t.height, 360);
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
  c.width = 0;
  CHECK(!write_init_segment(c, out, &error));
  CHECK_EQ(error, "picture size missing");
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
