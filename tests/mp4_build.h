// mp4_build.h — MP4 boxes made by hand, for tests that control every byte
// (Steps C1.3, C1.5).

#pragma once

#include <initializer_list>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "mp4/box.h"
#include "mp4/fragment.h"

using namespace wr;
using namespace wr::mp4;

// ---------------------------------------------------------------------------
// Building boxes by hand.
// ---------------------------------------------------------------------------
inline Bytes box(const char (&type)[5], const Bytes& payload) {
  ByteWriter w;
  w.u32(uint32_t(8 + payload.size()));
  w.u32(fourcc(type));
  w.bytes(payload.data(), payload.size());
  return w.buffer();
}
inline Bytes full_box(const char (&type)[5], uint8_t version, uint32_t flags, const Bytes& payload) {
  ByteWriter w;
  w.u32(uint32_t(version) << 24 | flags);
  w.bytes(payload.data(), payload.size());
  return box(type, w.buffer());
}
inline Bytes cat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}
inline Bytes u32s(std::initializer_list<uint32_t> values) {
  ByteWriter w;
  for (uint32_t v : values) w.u32(v);
  return w.buffer();
}

constexpr uint32_t kPFrame = 0x01010000;  // depends on others, not a keyframe
constexpr uint32_t kIFrame = 0x02000000;  // depends on nothing, a keyframe

// The init part: one video track (id 1, 1000 ticks/s) with EMPTY tables, and
// trex defaults "40 ticks, size 0, a P frame" — which fragments may override.
inline Bytes init(bool with_trex = true, uint32_t tracks = 1) {
  Bytes traks, trexs;
  for (uint32_t id = 1; id <= tracks; id++) {
    Bytes tkhd = full_box("tkhd", 0, 0, u32s({0, 0, id, 0, 0}));
    Bytes mdhd = full_box("mdhd", 0, 0, u32s({0, 0, 1000, 0, 0}));
    Bytes hdlr = full_box("hdlr", 0, 0, cat({u32s({0, fourcc("vide"), 0, 0, 0}), Bytes{0}}));
    // stsd: one sample entry, avc1 = 78 fixed bytes (data reference 1, 64x48), then avcC.
    Bytes entry(78, 0);
    entry[7] = 1;
    entry[25] = 64;
    entry[27] = 48;
    Bytes avcc = box("avcC", from_hex("01 42c00a ff e1 0004 6742c00a 01 0002 68ce"));
    Bytes stsd = full_box("stsd", 0, 0, cat({u32s({1}), box("avc1", cat({entry, avcc}))}));
    Bytes stbl = box("stbl", cat({stsd, full_box("stsz", 0, 0, u32s({0, 0}))}));
    traks = cat({traks, box("trak", cat({tkhd, box("mdia", cat({mdhd, hdlr, box("minf", stbl)}))}))});
    //                                      track  description  duration  size  flags
    trexs = cat({trexs, full_box("trex", 0, 0, u32s({id, 1, 40, 0, kPFrame}))});
  }
  return box("moov", with_trex ? cat({traks, box("mvex", trexs)}) : traks);
}

// ftyp / styp: major brand, minor version 0, then the compatible brands.
inline Bytes brands_box(const char (&type)[5], std::initializer_list<std::string> brands) {
  Bytes p;
  auto put = [&](const std::string& b) { p.insert(p.end(), b.begin(), b.begin() + 4); };
  put(*brands.begin());
  p.insert(p.end(), 4, 0);
  for (const std::string& b : brands) put(b);
  return box(type, p);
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
  bool second_run = false;         // an extra, empty trun (CMAF allows one per traf)

  Bytes moof(uint32_t data_offset) const {
    Bytes trun = u32s({count});
    if (trun_flags & kTrunDataOffset) trun = cat({trun, u32s({data_offset})});
    trun = cat({trun, first_flags, rows});
    ByteWriter t;
    t.u32(uint32_t(start >> 32));
    t.u32(uint32_t(start));
    Bytes traf = box("traf", cat({full_box("tfhd", 0, tfhd_flags, cat({u32s({track}), tfhd_fields})),
                                  tfdt ? full_box("tfdt", 1, 0, t.buffer()) : Bytes{},
                                  full_box("trun", trun_version, trun_flags, trun),
                                  second_run ? full_box("trun", 0, 0, u32s({0})) : Bytes{}}));
    return box("moof", cat({full_box("mfhd", 0, 0, u32s({sequence})), traf}));
  }
  Bytes build() const {
    size_t moof_size = moof(0).size();
    return cat({moof(uint32_t(int64_t(moof_size) + 8 + shift)), box("mdat", media)});
  }
};

