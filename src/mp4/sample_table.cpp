// sample_table.cpp — Step C1.2: decode the classic sample tables. See sample_table.h.

#include "mp4/sample_table.h"

#include "core/bytes.h"
#include "mp4/box.h"

namespace wr::mp4 {

namespace {

// Two reads in ONE expression (`r.u32() << 32 | r.u32()`) may run in either
// order — C++ does not say which operand is evaluated first. Separate statements.
uint64_t u64(ByteReader& r) {
  uint64_t high = r.u32();
  uint64_t low = r.u32();
  return high << 32 | low;
}

// Where each box of one track sits (payload after version + flags) — collected
// in one walk over the file, decoded afterwards.
struct Raw {
  struct Ref {
    const uint8_t* p = nullptr;
    size_t n = 0;
    uint8_t version = 0;
    bool found = false;
  };
  Ref tkhd, mdhd, hdlr, stsd, entry, avcC, stts, ctts, stss, stsc, stsz, stco, co64;
  uint32_t entry_type = 0;
};

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

// Every table starts with an entry count, then fixed-size rows. The count is
// untrusted: check that the rows are really there before using it, so a
// count of four billion cannot make us allocate or loop four billion times.
bool rows(const Raw::Ref& box, size_t row_size, ByteReader& r, uint32_t& count) {
  r = ByteReader(box.p, box.n);
  count = r.u32();
  return r.ok() && uint64_t(count) * row_size == r.remaining();
}

bool decode(const Raw& raw, size_t file_size, Track& t, std::string* error) {
  const std::string name = "track " + std::to_string(t.id) + ": ";

  // --- tkhd: track id (v0: 32-bit times, v1: 64-bit times before it)
  if (raw.tkhd.found) {
    ByteReader r(raw.tkhd.p, raw.tkhd.n);
    r.skip(raw.tkhd.version == 1 ? 16 : 8);  // creation + modification time
    t.id = r.u32();
  }
  // --- mdhd: this track's clock
  if (!raw.mdhd.found) return fail(error, name + "no mdhd");
  {
    ByteReader r(raw.mdhd.p, raw.mdhd.n);
    bool v1 = raw.mdhd.version == 1;
    r.skip(v1 ? 16 : 8);
    t.timescale = r.u32();
    t.duration = v1 ? u64(r) : r.u32();
    if (!r.ok() || t.timescale == 0) return fail(error, name + "bad mdhd");
  }
  // --- hdlr: what kind of track
  if (raw.hdlr.found) {
    ByteReader r(raw.hdlr.p, raw.hdlr.n);
    r.skip(4);  // pre_defined
    t.handler = r.u32();
  }
  // --- the sample entry: codec, and for video the picture size
  t.codec = raw.entry_type;
  if (raw.entry.found && t.handler == fourcc("vide")) {
    // 6 reserved, u16 data_reference_index, 16 bytes pre_defined/reserved, then width, height
    ByteReader r(raw.entry.p, raw.entry.n);
    r.skip(24);
    t.width = r.u16();
    t.height = r.u16();
  }
  if (raw.avcC.found) {
    std::string why;
    t.avc = read_avc_config(raw.avcC.p, raw.avcC.n, &why);
    if (!t.avc) return fail(error, name + why);
  }

  // ---------------------------------------------------------------- stsz
  // u32 sample_size (0 = sizes differ, one row each follows), u32 sample_count
  if (!raw.stsz.found) return true;  // no sample table at all
  ByteReader r(raw.stsz.p, raw.stsz.n);
  uint32_t constant = r.u32();
  uint32_t count = r.u32();
  if (!r.ok()) return fail(error, name + "stsz too short");
  if (constant == 0 && uint64_t(count) * 4 != r.remaining()) return fail(error, name + "stsz rows do not match its count");
  // With one size for all, the count is bounded only by the file it must fit in.
  if (constant != 0 && uint64_t(count) * constant > file_size) return fail(error, name + "stsz: samples larger than the file");
  if (count == 0) return true;  // a fragmented file: the samples are in moof boxes
  t.samples.resize(count);
  for (Sample& s : t.samples) s.size = constant ? constant : r.u32();

  // ---------------------------------------------------------------- stts
  // rows of { u32 sample_count, u32 sample_delta }: "the next N samples last D ticks each"
  uint32_t n;
  if (!raw.stts.found || !rows(raw.stts, 8, r, n)) return fail(error, name + "stts missing or malformed");
  {
    uint64_t time = 0;
    size_t i = 0;
    for (uint32_t e = 0; e < n; e++) {
      uint32_t run = r.u32();  // separate declarators run in order
      uint32_t delta = r.u32();
      for (uint32_t k = 0; k < run; k++, i++) {
        if (i >= count) return fail(error, name + "stts covers more samples than stsz");
        t.samples[i].decode_time = time;
        t.samples[i].duration = delta;
        time += delta;
      }
    }
    if (i != count) return fail(error, name + "stts covers " + std::to_string(i) + " of " + std::to_string(count) + " samples");
  }

  // ---------------------------------------------------------------- ctts
  // rows of { u32 sample_count, sample_offset } — offset unsigned in v0, signed in v1
  if (raw.ctts.found) {
    if (!rows(raw.ctts, 8, r, n)) return fail(error, name + "ctts malformed");
    size_t i = 0;
    for (uint32_t e = 0; e < n; e++) {
      uint32_t run = r.u32();
      uint32_t raw_offset = r.u32();
      int64_t offset = raw.ctts.version == 1 ? int64_t(int32_t(raw_offset)) : int64_t(raw_offset);
      for (uint32_t k = 0; k < run; k++, i++) {
        if (i >= count) return fail(error, name + "ctts covers more samples than stsz");
        t.samples[i].display_offset = offset;
      }
    }
    if (i != count) return fail(error, name + "ctts does not cover every sample");
  }

  // ---------------------------------------------------------------- stss
  // rows of u32 sample_number (1-based). No stss at all: every sample is a keyframe.
  if (raw.stss.found) {
    if (!rows(raw.stss, 4, r, n)) return fail(error, name + "stss malformed");
    for (uint32_t e = 0; e < n; e++) {
      uint32_t number = r.u32();
      if (number == 0 || number > count) return fail(error, name + "stss names sample " + std::to_string(number));
      t.samples[number - 1].keyframe = true;
    }
  } else {
    for (Sample& s : t.samples) s.keyframe = true;
  }

  // ---------------------------------------------------------------- stco / co64
  std::vector<uint64_t> chunk_offsets;
  if (raw.stco.found) {
    if (!rows(raw.stco, 4, r, n)) return fail(error, name + "stco malformed");
    for (uint32_t e = 0; e < n; e++) chunk_offsets.push_back(r.u32());
  } else if (raw.co64.found) {
    if (!rows(raw.co64, 8, r, n)) return fail(error, name + "co64 malformed");
    for (uint32_t e = 0; e < n; e++) chunk_offsets.push_back(u64(r));
  } else {
    return fail(error, name + "no chunk offsets (stco / co64)");
  }

  // ---------------------------------------------------------------- stsc
  // rows of { u32 first_chunk, u32 samples_per_chunk, u32 sample_description_index }.
  // Run-length coded by chunk: a row holds from its first_chunk up to the next row's.
  //   { 1, 15, 1 }            every chunk has 15 samples
  //   { 1, 10, 1 } { 5, 3, 1} chunks 1–4 have 10, chunk 5 onwards 3
  if (!raw.stsc.found || !rows(raw.stsc, 12, r, n) || n == 0) return fail(error, name + "stsc missing or malformed");
  struct Run { uint32_t first_chunk, per_chunk; };
  std::vector<Run> runs;
  for (uint32_t e = 0; e < n; e++) {
    Run run;
    run.first_chunk = r.u32();
    run.per_chunk = r.u32();
    r.skip(4);
    if (run.first_chunk == 0 || (!runs.empty() && run.first_chunk <= runs.back().first_chunk))
      return fail(error, name + "stsc rows out of order");
    runs.push_back(run);
  }
  if (runs[0].first_chunk != 1) return fail(error, name + "stsc does not start at chunk 1");

  // Walk chunk by chunk, sample by sample.
  size_t i = 0, run = 0;
  for (uint32_t chunk = 1; chunk <= chunk_offsets.size(); chunk++) {
    if (run + 1 < runs.size() && chunk >= runs[run + 1].first_chunk) run++;
    uint64_t offset = chunk_offsets[chunk - 1];
    for (uint32_t k = 0; k < runs[run].per_chunk; k++, i++) {
      if (i >= count) return fail(error, name + "chunks hold more samples than stsz has");
      Sample& s = t.samples[i];
      s.chunk = chunk;
      s.offset = offset;
      if (offset > file_size || s.size > file_size - offset)
        return fail(error, name + "sample " + std::to_string(i + 1) + " lies outside the file");
      offset += s.size;  // next sample of this chunk follows directly
    }
  }
  if (i != count) return fail(error, name + "chunks hold " + std::to_string(i) + " of " + std::to_string(count) + " samples");
  return true;
}

}  // namespace

std::optional<std::vector<Track>> read_tracks(const uint8_t* file, size_t size, std::string* error) {
  std::vector<Raw> raws;
  std::vector<uint32_t> path;  // types from the top down to the current box

  std::string why;
  bool ok = walk(
      file, size,
      [&](const Box& b) {
        path.resize(size_t(b.depth));
        path.push_back(b.type);
        if (b.type == fourcc("trak") && b.depth == 1 && path[0] == fourcc("moov")) raws.emplace_back();
        if (raws.empty() || path.size() < 2 || path[0] != fourcc("moov") || path[1] != fourcc("trak")) return;

        Raw& raw = raws.back();
        Raw::Ref ref{b.payload, b.payload_size, b.version, true};
        uint32_t parent = path.size() >= 2 ? path[path.size() - 2] : 0;
        switch (b.type) {
          case fourcc("tkhd"): raw.tkhd = ref; break;
          case fourcc("mdhd"): raw.mdhd = ref; break;
          case fourcc("hdlr"): if (parent == fourcc("mdia")) raw.hdlr = ref; break;
          case fourcc("stts"): raw.stts = ref; break;
          case fourcc("ctts"): raw.ctts = ref; break;
          case fourcc("stss"): raw.stss = ref; break;
          case fourcc("stsc"): raw.stsc = ref; break;
          case fourcc("stsz"): raw.stsz = ref; break;
          case fourcc("stco"): raw.stco = ref; break;
          case fourcc("co64"): raw.co64 = ref; break;
          case fourcc("avcC"): raw.avcC = ref; break;
          default:
            // The first child of stsd is the sample entry, whatever its type.
            if (parent == fourcc("stsd") && !raw.entry.found) {
              raw.entry = ref;
              raw.entry_type = b.type;
            }
        }
      },
      &why);
  if (!ok) return fail(error, why), std::nullopt;

  std::vector<Track> tracks(raws.size());
  for (size_t i = 0; i < raws.size(); i++) {
    tracks[i].id = uint32_t(i + 1);  // until tkhd says otherwise
    if (!decode(raws[i], size, tracks[i], error)) return std::nullopt;
  }
  if (!read_fragments(file, size, tracks, error)) return std::nullopt;  // C1.3
  return tracks;
}

}  // namespace wr::mp4
