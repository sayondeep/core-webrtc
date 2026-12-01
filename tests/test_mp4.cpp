// Step C1.1 — MP4 box reader (src/mp4/box.h).

#include <string>
#include <vector>

#include "core/bytes.h"
#include "mp4/box.h"
#include "test.h"
#include "test_data.h"

using namespace wr;

// Walk `hex` and return the tree as text: one "type@offset+size" per box,
// children in parentheses.   "moov@0+16(free@8+8)"
static std::string tree(const Bytes& data, std::string* error = nullptr) {
  std::string out;
  int depth = 0;
  bool ok = mp4::walk(
      data.data(), data.size(),
      [&](const mp4::Box& b) {
        while (depth > b.depth) out += ")", depth--;
        if (b.depth > depth) out += "(", depth++;
        else if (!out.empty()) out += " ";
        out += mp4::fourcc_text(b.type) + "@" + std::to_string(b.offset) + "+" + std::to_string(b.size);
      },
      error);
  while (depth-- > 0) out += ")";
  return ok ? out : "ERROR";
}
static std::string tree(const std::string& hex, std::string* error = nullptr) { return tree(from_hex(hex), error); }

TEST(mp4_fourcc_is_four_characters_in_one_integer) {
  CHECK_EQ(mp4::fourcc("moov"), 0x6d6f6f76u);
  CHECK_EQ(mp4::fourcc_text(0x6d6f6f76), "moov");
  CHECK_EQ(mp4::fourcc_text(mp4::fourcc("url ")), "url ");
  CHECK_EQ(mp4::fourcc_text(0xa96e616d), "?nam");  // old QuickTime types start with 0xA9
}

TEST(mp4_boxes_follow_each_other) {
  //            size=8   'free'    size=12  'mdat'   4 bytes of media
  CHECK_EQ(tree("00000008 66726565 0000000c 6d646174 01020304"), "free@0+8 mdat@8+12");
  CHECK_EQ(tree(""), "");  // an empty file has no boxes, and that is not an error
}

TEST(mp4_container_boxes_form_a_tree) {
  // moov { trak { free } free } mdat
  CHECK_EQ(tree("00000020 6d6f6f76"
                "  00000010 7472616b"
                "    00000008 66726565"
                "  00000008 66726565"
                "00000008 6d646174"),
           "moov@0+32(trak@8+16(free@16+8) free@24+8) mdat@32+8");
}

TEST(mp4_unknown_type_is_opaque) {
  // 'zzzz' holds bytes that look like a box. We must not look inside:
  // only the type tells whether a payload is a list of boxes.
  CHECK_EQ(tree("00000010 7a7a7a7a 00000008 66726565 00000008 66726565"), "zzzz@0+16 free@16+8");
  CHECK(mp4::box_info(mp4::fourcc("zzzz")) == nullptr);
}

TEST(mp4_size_1_means_64_bit_size_follows) {
  //            size=1   'mdat'   largesize = 20            4 bytes     next box
  Bytes data = from_hex("00000001 6d646174 0000000000000014 01020304 00000008 66726565");
  CHECK_EQ(tree(data), "mdat@0+20 free@20+8");
  mp4::walk(data.data(), data.size(), [](const mp4::Box& b) {
    if (b.type != mp4::fourcc("mdat")) return;
    CHECK_EQ(b.header_size, 16u);
    CHECK_EQ(b.payload_size, size_t(4));
    CHECK_EQ(b.payload[0], 0x01);
  });
}

TEST(mp4_size_0_means_to_the_end_of_the_file) {
  // How a recorder can start an mdat before it knows how long it will be.
  Bytes data = from_hex("00000008 66726565 00000000 6d646174 0102030405");
  CHECK_EQ(tree(data), "free@0+8 mdat@8+13");
  bool seen = false;
  mp4::walk(data.data(), data.size(), [&](const mp4::Box& b) {
    if (b.type == mp4::fourcc("mdat")) seen = b.to_end && b.payload_size == 5;
  });
  CHECK(seen);

  // Inside another box there is no "end of the file" to run to.
  std::string error;
  CHECK_EQ(tree("00000010 6d6f6f76 00000000 66726565", &error), "ERROR");
  CHECK(error.find("size 0") != std::string::npos);
}

TEST(mp4_uuid_box_has_a_16_byte_extended_type) {
  Bytes data = from_hex("0000001a 75756964 000102030405060708090a0b0c0d0e0f aabb");
  mp4::walk(data.data(), data.size(), [](const mp4::Box& b) {
    CHECK_EQ(b.header_size, 24u);
    CHECK_EQ(b.payload_size, size_t(2));
    CHECK_EQ(b.payload[0], 0xaa);
  });
  CHECK_EQ(tree(data), "uuid@0+26");
}

TEST(mp4_full_box_starts_with_version_and_flags) {
  //                      size=16  'mfhd'   v=0 flags=0  sequence number 7
  Bytes data = from_hex("00000010 6d666864 00000000 00000007"
                        //size=16  'tfdt'   v=1 f=0x000102  (payload cut short for the test)
                        "00000010 74666474 01000102 aabbccdd");
  std::vector<std::string> seen;
  mp4::walk(data.data(), data.size(), [&](const mp4::Box& b) {
    seen.push_back(mp4::fourcc_text(b.type) + " v" + std::to_string(b.version) + " f" + std::to_string(b.flags) +
                   " payload " + to_hex(b.payload, b.payload_size));
  });
  CHECK_EQ(seen.size(), size_t(2));
  CHECK_EQ(seen[0], "mfhd v0 f0 payload 00000007");      // version + flags already taken off
  CHECK_EQ(seen[1], "tfdt v1 f258 payload aabbccdd");    // 0x000102 = 258
}

TEST(mp4_sample_entry_has_fixed_fields_before_its_child_boxes) {
  // stsd (full) { entry_count=1, avc1 { 78 bytes of fields, avcC } }
  std::string avc1_fields(78 * 2, '0');
  std::string avcC = "0000000c 61766343 01420000";                      // 12 bytes
  std::string avc1 = "00000062 61766331" + avc1_fields + avcC;          // 8 + 78 + 12 = 98 = 0x62
  std::string stsd = "00000072 73747364 00000000 00000001" + avc1;      // 16 + 98 = 114 = 0x72
  CHECK_EQ(tree(stsd), "stsd@0+114(avc1@16+98(avcC@102+12))");
}

TEST(mp4_loose_container_with_foreign_contents_is_skipped_not_fatal) {
  // QuickTime writes 'udta' with a 4-byte zero terminator after its boxes:
  // not a legal box list. We keep walking and treat the udta as opaque.
  CHECK_EQ(tree("00000014 75647461 00000008 66726565 00000000 00000008 66726565"), "udta@0+20 free@20+8");
  // A clean one is entered as usual.
  CHECK_EQ(tree("00000010 75647461 00000008 66726565"), "udta@0+16(free@8+8)");
}

TEST(mp4_malformed_sizes_are_rejected) {
  std::string error;
  // Claims 32 bytes, the file has 12: a truncated download, or a lie.
  CHECK_EQ(tree("00000020 6d646174 01020304", &error), "ERROR");
  CHECK(error.find("only 12 byte(s) remain") != std::string::npos);

  // A size smaller than the header itself would make the walk loop forever.
  CHECK_EQ(tree("00000004 66726565 00000000", &error), "ERROR");
  CHECK(error.find("smaller than its own header") != std::string::npos);

  // A child that sticks out of its parent.
  CHECK_EQ(tree("00000010 6d6f6f76 00000020 66726565", &error), "ERROR");
  CHECK(error.find("at offset 8") != std::string::npos);

  // Leftover bytes that cannot be a header.
  CHECK_EQ(tree("00000008 66726565 0000", &error), "ERROR");
  CHECK(error.find("2 stray byte(s)") != std::string::npos);

  // 64-bit size announced, file ends before it.
  CHECK_EQ(tree("00000001 6d646174 00000000", &error), "ERROR");

  // A 64-bit size far beyond the buffer must not wrap around on a 32-bit chip.
  CHECK_EQ(tree("00000001 6d646174 ffffffffffffffff", &error), "ERROR");

  // A full box with no room for version + flags.
  CHECK_EQ(tree("00000008 6d766864", &error), "ERROR");
}

TEST(mp4_nesting_depth_is_limited) {
  // 40 moov boxes inside each other: no real file does this; a hostile one might,
  // to overflow the reader's stack.
  std::string hex;
  for (int i = 40; i >= 1; i--) {
    char size[16];
    std::snprintf(size, sizeof size, "%08x", unsigned(8 * i));
    hex += std::string(size) + "6d6f6f76";
  }
  std::string error;
  CHECK_EQ(tree(hex, &error), "ERROR");
  CHECK(error.find("too deep") != std::string::npos);
}

// The real thing: two seconds of a canvas, recorded by Chrome's MediaRecorder
// as H.264 in MP4 (web/record.html). Chrome cannot know how long a recording
// will get, so it writes the fragmented layout — the one a camera uploads.
TEST(mp4_chrome_recording_is_a_fragmented_mp4) {
  std::string file = test_data("chrome_fragmented.mp4");
  CHECK_EQ(file.size(), size_t(12423));

  std::string top_level, avcc_path, brands;
  std::vector<std::string> path;  // types from the top level down to the current box
  uint64_t top_level_bytes = 0;
  size_t media_bytes = 0;
  uint32_t tfhd_flags = 0;
  bool extends = false;

  std::string error;
  bool ok = mp4::walk(
      reinterpret_cast<const uint8_t*>(file.data()), file.size(),
      [&](const mp4::Box& b) {
        path.resize(size_t(b.depth));
        path.push_back(mp4::fourcc_text(b.type));
        if (b.depth == 0) {
          top_level += (top_level.empty() ? "" : " ") + path.back();
          top_level_bytes += b.size;
        }
        if (b.type == mp4::fourcc("avcC"))
          for (const std::string& p : path) avcc_path += "/" + p;
        if (b.type == mp4::fourcc("mdat")) media_bytes = b.payload_size;
        if (b.type == mp4::fourcc("mvex")) extends = true;
        if (b.type == mp4::fourcc("tfhd")) tfhd_flags = b.flags;
        if (auto ft = mp4::read_file_type(b))
          for (uint32_t brand : ft->compatible) brands += mp4::fourcc_text(brand) + " ";
      },
      &error);
  CHECK(ok);
  CHECK_EQ(error, "");

  // Description first, then media in pieces; the index at the end is optional.
  CHECK_EQ(top_level, "ftyp moov moof mdat mfra");
  CHECK_EQ(top_level_bytes, uint64_t(file.size()));  // the boxes cover the file exactly
  CHECK(extends);                                    // moov/mvex: "more follows in fragments"
  CHECK_EQ(brands, "isom iso6 iso2 avc1 mp41 ");
  // The H.264 setup sits seven boxes deep, after the sample entry's fixed fields.
  CHECK_EQ(avcc_path, "/moov/trak/mdia/minf/stbl/stsd/avc1/avcC");
  CHECK_EQ(media_bytes, size_t(11011));
  // 0x020000 default-base-is-moof | 0x000020 default-sample-flags-present (decoded in C1.3)
  CHECK_EQ(tfhd_flags, 0x020020u);
}

TEST(mp4_ftyp_lists_brands) {
  //                      size=24  'ftyp'   'isom'   minor=512 'iso6'   'mp41'
  Bytes data = from_hex("00000018 66747970 69736f6d 00000200 69736f36 6d703431");
  bool seen = false;
  mp4::walk(data.data(), data.size(), [&](const mp4::Box& b) {
    auto ft = mp4::read_file_type(b);
    CHECK(ft.has_value());
    if (!ft) return;
    seen = true;
    CHECK_EQ(mp4::fourcc_text(ft->major_brand), "isom");
    CHECK_EQ(ft->minor_version, 512u);
    CHECK_EQ(ft->compatible.size(), size_t(2));
    CHECK_EQ(mp4::fourcc_text(ft->compatible[1]), "mp41");
  });
  CHECK(seen);

  // Not a file-type box, or a brand list cut in the middle of a brand.
  Bytes other = from_hex("00000008 66726565");
  mp4::walk(other.data(), other.size(), [](const mp4::Box& b) { CHECK(!mp4::read_file_type(b)); });
  Bytes cut = from_hex("00000012 66747970 69736f6d 00000200 6973");
  mp4::walk(cut.data(), cut.size(), [](const mp4::Box& b) { CHECK(!mp4::read_file_type(b)); });
}
