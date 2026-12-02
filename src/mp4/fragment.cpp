// fragment.cpp — Step C1.3: read moof boxes. See fragment.h.

#include "mp4/fragment.h"

#include "core/bytes.h"
#include "mp4/box.h"
#include "mp4/sample_table.h"

namespace wr::mp4 {

SampleFlags decode_sample_flags(uint32_t b) {
  SampleFlags f;
  f.is_leading = uint8_t(b >> 26 & 3);
  f.depends_on = uint8_t(b >> 24 & 3);
  f.is_depended_on = uint8_t(b >> 22 & 3);
  f.has_redundancy = uint8_t(b >> 20 & 3);
  f.padding = uint8_t(b >> 17 & 7);
  f.non_sync = (b >> 16 & 1) != 0;
  f.priority = uint16_t(b & 0xffff);
  return f;
}

uint32_t encode_sample_flags(const SampleFlags& f) {
  return uint32_t(f.is_leading & 3) << 26 | uint32_t(f.depends_on & 3) << 24 | uint32_t(f.is_depended_on & 3) << 22 |
         uint32_t(f.has_redundancy & 3) << 20 | uint32_t(f.padding & 7) << 17 | uint32_t(f.non_sync) << 16 | f.priority;
}

namespace {

uint64_t u64(ByteReader& r) {
  uint64_t high = r.u32();
  uint64_t low = r.u32();
  return high << 32 | low;
}

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

struct Ref {
  const uint8_t* p = nullptr;
  size_t n = 0;
  uint8_t version = 0;
  uint32_t flags = 0;
  bool found = false;
};
struct RawTraf {
  Ref tfhd, tfdt;
  std::vector<Ref> truns;  // a traf may hold several runs
};
struct RawMoof {
  uint64_t offset = 0;
  uint64_t size = 0;
  Ref mfhd;
  std::vector<RawTraf> trafs;
};
struct Range {
  uint64_t begin, end;  // an mdat's payload
};
struct Defaults {
  uint32_t duration = 0, size = 0, flags = 0;
};

bool inside_mdat(const std::vector<Range>& mdats, uint64_t offset, uint32_t size) {
  for (const Range& m : mdats)
    if (offset >= m.begin && offset <= m.end && size <= m.end - offset) return true;
  return false;
}

}  // namespace

bool read_fragments(const uint8_t* file, size_t size, std::vector<Track>& tracks, std::string* error) {
  std::vector<RawMoof> moofs;
  std::vector<Ref> trexs;
  std::vector<Range> mdats;
  std::vector<uint32_t> path;

  std::string why;
  bool ok = walk(
      file, size,
      [&](const Box& b) {
        path.resize(size_t(b.depth));
        path.push_back(b.type);
        uint32_t parent = path.size() >= 2 ? path[path.size() - 2] : 0;
        Ref ref{b.payload, b.payload_size, b.version, b.flags, true};

        if (b.depth == 0) {
          if (b.type == fourcc("moof")) {
            moofs.emplace_back();
            moofs.back().offset = b.offset;
            moofs.back().size = b.size;
          } else if (b.type == fourcc("mdat")) {
            uint64_t begin = uint64_t(b.payload - file);
            mdats.push_back({begin, begin + b.payload_size});
          }
          return;
        }
        if (path[0] == fourcc("moov")) {
          if (b.type == fourcc("trex") && parent == fourcc("mvex")) trexs.push_back(ref);
          return;
        }
        if (path[0] != fourcc("moof") || moofs.empty()) return;
        RawMoof& m = moofs.back();
        if (parent == fourcc("moof")) {
          if (b.type == fourcc("mfhd")) m.mfhd = ref;
          if (b.type == fourcc("traf")) m.trafs.emplace_back();
        } else if (parent == fourcc("traf") && !m.trafs.empty()) {
          RawTraf& t = m.trafs.back();
          if (b.type == fourcc("tfhd")) t.tfhd = ref;
          if (b.type == fourcc("tfdt")) t.tfdt = ref;
          if (b.type == fourcc("trun")) t.truns.push_back(ref);
        }
      },
      &why);
  if (!ok) return fail(error, why);
  if (moofs.empty()) return true;  // a classic file

  // ---------------------------------------------------------------- trex
  // u32 track_ID, u32 default_sample_description_index, then the three defaults.
  struct Trex {
    uint32_t track;
    Defaults d;
  };
  std::vector<Trex> trex;
  for (const Ref& ref : trexs) {
    ByteReader r(ref.p, ref.n);
    Trex t;
    t.track = r.u32();
    r.skip(4);
    t.d.duration = r.u32();
    t.d.size = r.u32();
    t.d.flags = r.u32();
    if (!r.ok()) return fail(error, "trex too short");
    trex.push_back(t);
  }

  // Each track's timeline carries on from where moov's own samples (if any) end.
  std::vector<uint64_t> next_time(tracks.size(), 0);
  for (size_t k = 0; k < tracks.size(); k++)
    if (!tracks[k].samples.empty()) next_time[k] = tracks[k].samples.back().decode_time + tracks[k].samples.back().duration;

  uint32_t last_sequence = 0;
  for (size_t m = 0; m < moofs.size(); m++) {
    const RawMoof& moof = moofs[m];
    std::string where = "moof at " + std::to_string(moof.offset) + ": ";

    // ---------------------------------------------------------------- mfhd
    if (!moof.mfhd.found) return fail(error, where + "no mfhd");
    ByteReader mr(moof.mfhd.p, moof.mfhd.n);
    uint32_t sequence = mr.u32();
    if (!mr.ok()) return fail(error, where + "mfhd too short");
    if (m > 0 && sequence <= last_sequence)
      return fail(error, where + "sequence number " + std::to_string(sequence) + " after " +
                             std::to_string(last_sequence) + ": fragments must count up");
    last_sequence = sequence;

    uint64_t previous_end = moof.offset;  // implicit base of the first traf
    for (const RawTraf& traf : moof.trafs) {
      // ---------------------------------------------------------------- tfhd
      if (!traf.tfhd.found) return fail(error, where + "traf without tfhd");
      ByteReader h(traf.tfhd.p, traf.tfhd.n);
      uint32_t f = traf.tfhd.flags;
      uint32_t id = h.u32();
      size_t k = 0;
      while (k < tracks.size() && tracks[k].id != id) k++;
      if (k == tracks.size()) return fail(error, where + "frames for track " + std::to_string(id) + ", which moov does not have");
      Defaults d;
      bool has_trex = false;
      for (const Trex& t : trex)
        if (t.track == id) d = t.d, has_trex = true;
      if (!has_trex) return fail(error, where + "no trex for track " + std::to_string(id) + " in moov/mvex");

      uint64_t base = (f & kTfhdDefaultBaseIsMoof) ? moof.offset : previous_end;
      if (f & kTfhdBaseDataOffset) base = u64(h);
      if (f & kTfhdSampleDescription) h.skip(4);
      if (f & kTfhdDefaultDuration) d.duration = h.u32();
      if (f & kTfhdDefaultSize) d.size = h.u32();
      if (f & kTfhdDefaultFlags) d.flags = h.u32();
      if (!h.ok()) return fail(error, where + "tfhd shorter than its flags say");

      Track& t = tracks[k];
      Fragment frag;
      frag.sequence = sequence;
      frag.moof_offset = moof.offset;
      frag.first_sample = t.samples.size();
      frag.expected_time = next_time[k];
      frag.moof_size = moof.size;
      frag.tracks_in_moof = uint32_t(moof.trafs.size());
      frag.tfhd_flags = f;
      frag.runs = uint32_t(traf.truns.size());

      // ---------------------------------------------------------------- tfdt
      // v0: u32, v1: u64 decode time. Without it the fragment continues the timeline.
      uint64_t time = next_time[k];
      if (traf.tfdt.found) {
        ByteReader r(traf.tfdt.p, traf.tfdt.n);
        time = traf.tfdt.version == 1 ? u64(r) : r.u32();
        if (!r.ok()) return fail(error, where + "tfdt too short");
        frag.has_tfdt = true;
      }
      frag.decode_time = time;

      // ---------------------------------------------------------------- trun
      uint64_t data = base;
      for (const Ref& trun : traf.truns) {
        ByteReader r(trun.p, trun.n);
        uint32_t tf = trun.flags;
        uint32_t count = r.u32();
        if (tf & kTrunDataOffset) {
          int64_t at = int64_t(base) + int32_t(r.u32());  // signed: data may lie before the base
          if (at < 0) return fail(error, where + "trun data offset points before the file");
          data = uint64_t(at);
        } else {
          frag.data_offset_in_every_run = false;
        }
        bool has_first = (tf & kTrunFirstSampleFlags) != 0;
        uint32_t first_flags = has_first ? r.u32() : 0;
        size_t row = 4 * (size_t((tf & kTrunDuration) != 0) + size_t((tf & kTrunSize) != 0) +
                          size_t((tf & kTrunFlags) != 0) + size_t((tf & kTrunCompositionOffset) != 0));
        if (!r.ok() || uint64_t(count) * row != r.remaining())
          return fail(error, where + "trun rows do not match its count of " + std::to_string(count));
        // Rows bound the count — unless there are no rows: then every frame has the
        // default size, and they must all fit in the file before we make room for them.
        if (row == 0 && count > 0 && (d.size == 0 || uint64_t(count) * d.size > size))
          return fail(error, where + "trun: " + std::to_string(count) + " frames of the default size do not fit in the file");

        for (uint32_t i = 0; i < count; i++) {
          Sample s;
          s.duration = (tf & kTrunDuration) ? r.u32() : d.duration;
          s.size = (tf & kTrunSize) ? r.u32() : d.size;
          uint32_t flags = (tf & kTrunFlags) ? r.u32() : d.flags;
          if (i == 0 && has_first) flags = first_flags;
          if (tf & kTrunCompositionOffset) {
            uint32_t c = r.u32();
            s.display_offset = trun.version == 1 ? int64_t(int32_t(c)) : int64_t(c);
          }
          s.keyframe = decode_sample_flags(flags).keyframe();
          s.fragment = sequence;
          s.decode_time = time;
          s.offset = data;
          time += s.duration;
          data += s.size;
          if (!inside_mdat(mdats, s.offset, s.size))
            return fail(error, where + "frame " + std::to_string(i + 1) + " (" + std::to_string(s.size) + " bytes at " +
                                   std::to_string(s.offset) + ") lies outside every mdat");
          t.samples.push_back(s);
        }
      }
      frag.sample_count = t.samples.size() - frag.first_sample;
      t.fragments.push_back(frag);
      next_time[k] = time;
      previous_end = data;
    }
  }
  return true;
}

}  // namespace wr::mp4
