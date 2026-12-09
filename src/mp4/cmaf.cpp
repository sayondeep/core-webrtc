// cmaf.cpp — Step C1.5: the CMAF structure rules, one finding each. See cmaf.h.

#include "mp4/cmaf.h"

#include <cstdint>

#include <cstdio>
#include <cstring>

#include "mp4/box.h"
#include "mp4/sample_table.h"

namespace wr::mp4 {

size_t CmafReport::failures() const {
  size_t n = 0;
  for (const CmafFinding& f : findings) n += f.verdict == Verdict::fail;
  return n;
}

const CmafFinding* CmafReport::find(const char* id) const {
  for (const CmafFinding& f : findings)
    if (std::strcmp(f.id, id) == 0) return &f;
  return nullptr;
}

namespace {

// A rule that every fragment must pass: counts them, remembers the first that does not.
struct PerFragment {
  size_t total = 0, bad = 0;
  std::string first;
  void check(bool ok, const Fragment& f, const std::string& what) {
    total++;
    if (ok) return;
    if (bad++ == 0) first = "moof at " + std::to_string(f.moof_offset) + " (sequence " + std::to_string(f.sequence) + "): " + what;
  }
  std::string detail() const {
    if (bad == 0) return "all " + std::to_string(total);
    return std::to_string(bad) + " of " + std::to_string(total) + " break it; first: " + first;
  }
};

std::string brands_text(const FileType& t) {
  std::string s = "major '" + fourcc_text(t.major_brand) + "', compatible:";
  for (uint32_t b : t.compatible) s += " " + fourcc_text(b);
  return s;
}

bool has_brand(const FileType& t, uint32_t brand) {
  if (t.major_brand == brand) return true;
  for (uint32_t b : t.compatible)
    if (b == brand) return true;
  return false;
}

// A top-level box: its type, where it starts, where its payload starts, where it ends.
struct TopBox {
  uint32_t type;
  uint64_t offset, payload, end;
};

// Segment indexes (C1.25c).
// A sidx promises: from (its end + first_offset), `referenced_size` bytes of whole boxes, lasting
// `subsegment_duration`, starting with a keyframe if starts_with_SAP. Players and servers trust
// it instead of reading the fragments (some servers take a segment's duration from it), so a
// wrong one is worse than none: checked against the fragments it points at.
// A function of its own, not inlined: its locals stay off check_cmaf's frame (the ingest receiver
// runs check_cmaf on a 16 KB thread in the P4's unit tests; inside it, they overflowed it).
[[gnu::noinline]] void check_indexes(const uint8_t* data, size_t size, const std::vector<TopBox>& top, const Track& t,
                                     CmafReport& report) {
  using Top = TopBox;
  size_t indexes = 0, wrong = 0;  // wrong: indexes with at least one problem
  std::string first_wrong;
  auto box_starts_at = [&](uint64_t at) {
    for (const Top& b : top)
      if (b.offset == at) return true;
    return false;
  };
  auto box_ends_at = [&](uint64_t at) {
    for (const Top& b : top)
      if (b.end == at) return true;
    return false;
  };
  for (const Top& b : top) {
    if (b.type != fourcc("sidx")) continue;
    indexes++;
    bool this_wrong = false;
    auto bad = [&](const std::string& why) {
      if (!this_wrong) wrong++;
      this_wrong = true;
      if (first_wrong.empty()) first_wrong = "sidx at " + std::to_string(b.offset) + ": " + why;
    };
    // The walk's payload of a full box starts AFTER version + flags (box.h): step back to them.
    const uint8_t* p = data + b.payload - 4;
    const uint64_t n = b.end - (b.payload - 4);
    auto u32 = [&](uint64_t at) { return uint32_t(p[at]) << 24 | uint32_t(p[at + 1]) << 16 | uint32_t(p[at + 2]) << 8 | p[at + 3]; };
    if (n < 4) {
      bad("too short");
      continue;
    }
    const bool v1 = p[0] == 1;
    const uint64_t fixed = 4 + 8 + (v1 ? 16 : 8) + 4;  // version/flags, ID + timescale, times, reserved + count
    if (n < fixed) {
      bad("too short");
      continue;
    }
    const uint32_t timescale = u32(8);
    const uint64_t first_offset = v1 ? uint64_t(u32(20)) << 32 | u32(24) : u32(16);
    const uint32_t count = u32(fixed - 4) & 0xffff;
    if (n < fixed + 12ull * count) {
      bad("its references run past the box");
      continue;
    }
    if (timescale == 0) bad("timescale 0");
    // Offsets from an upload are untrusted: an index points forward, inside the input.
    if (first_offset > size - b.end) {
      bad("first_offset " + std::to_string(first_offset) + " points past the input");
      continue;
    }
    uint64_t at = b.end + first_offset;
    for (uint32_t r = 0; r < count; r++) {
      const uint32_t word = u32(fixed + 12ull * r);
      const uint32_t duration = u32(fixed + 12ull * r + 4);
      const bool sap = u32(fixed + 12ull * r + 8) >> 31;
      const uint64_t end = at + (word & 0x7fffffffu);  // references lie back to back (no wrap: 31-bit sizes)
      if (word >> 31) {  // reference_type 1: another sidx, not media — it still takes its bytes
        at = end;
        continue;
      }
      if (!box_starts_at(at) || !box_ends_at(end)) {
        bad("bytes " + std::to_string(at) + "-" + std::to_string(end) + " are not whole boxes");
      } else {
        uint64_t sum = 0;
        const Fragment* first = nullptr;
        for (const Fragment& f : t.fragments) {
          if (f.moof_offset < at || f.moof_offset >= end) continue;
          if (!first) first = &f;
          for (size_t i = f.first_sample; i < f.first_sample + f.sample_count; i++) sum += t.samples[i].duration;
        }
        // The index may count in its own timescale (a packager's 30 for a 15360 track): compare
        // the two durations in the index's units, to within one of them (rounding).
        const bool too_long = timescale && sum > (UINT64_MAX - t.timescale) / timescale;  // crafted durations
        const uint64_t in_index = timescale && !too_long ? (sum * timescale + t.timescale / 2) / t.timescale : 0;
        const uint64_t diff = in_index > duration ? in_index - duration : duration - in_index;
        if (!first) bad("no fragment in bytes " + std::to_string(at) + "-" + std::to_string(end));
        else if (too_long) bad("its frames last longer than can be compared");
        else if (diff > 1)
          bad("subsegment_duration " + std::to_string(duration) + "/" + std::to_string(timescale) + " s, its frames last " +
              std::to_string(sum) + "/" + std::to_string(t.timescale) + " s");
        else if (sap && !(first->sample_count > 0 && t.samples[first->first_sample].keyframe))
          bad("says it starts with a keyframe; its first frame is not one");
      }
      at = end;
    }
  }
  if (indexes > 0)
    report.findings.push_back({"sidx", wrong == 0 ? Verdict::pass : Verdict::fail, "every sidx matches the fragments it indexes (whole boxes, duration, keyframe start)",
        wrong == 0 ? std::to_string(indexes) + " index(es)" : std::to_string(wrong) + " of " + std::to_string(indexes) + " wrong; first: " + first_wrong});
}

}  // namespace

std::optional<CmafReport> check_cmaf(const uint8_t* data, size_t size, std::string* error) {
  // ------------------------------------------------------------- the boxes
  std::vector<TopBox> top;
  std::optional<FileType> ftyp, styp;
  size_t traks = 0, trexs = 0, styps = 0;
  bool mvex = false;
  std::vector<uint32_t> path;
  std::string why;
  bool ok = walk(
      data, size,
      [&](const Box& b) {
        path.resize(size_t(b.depth));
        path.push_back(b.type);
        if (b.depth == 0) {
          top.push_back({b.type, b.offset, uint64_t(b.payload - data), b.offset + b.size});
          if (b.type == fourcc("ftyp") && !ftyp) ftyp = read_file_type(b);
          if (b.type == fourcc("styp")) {
            if (!styp) styp = read_file_type(b);
            styps++;
          }
        } else if (path[0] == fourcc("moov") && b.depth == 1) {
          if (b.type == fourcc("trak")) traks++;
          if (b.type == fourcc("mvex")) mvex = true;
        } else if (path[0] == fourcc("moov") && b.depth == 2 && path[1] == fourcc("mvex") && b.type == fourcc("trex")) {
          trexs++;
        }
      },
      &why);
  if (!ok) {
    if (error) *error = why;
    return std::nullopt;
  }
  auto tracks = read_tracks(data, size, &why);
  if (!tracks) {
    if (error) *error = why;
    return std::nullopt;
  }
  if (top.empty() || tracks->empty()) {
    if (error) *error = "no moov with a track: the input must start with the CMAF header (ftyp + moov)";
    return std::nullopt;
  }

  CmafReport report;
  auto add = [&](const char* id, bool pass, const std::string& rule, const std::string& detail) {
    report.findings.push_back({id, pass ? Verdict::pass : Verdict::fail, rule, detail});
  };
  auto note = [&](const char* id, const std::string& rule, const std::string& detail) {
    report.findings.push_back({id, Verdict::note, rule, detail});
  };

  // ------------------------------------------------------------- the header
  add("ftyp-first", top[0].type == fourcc("ftyp") && top.size() > 1 && top[1].type == fourcc("moov"),
      "the header is ftyp, then moov", "starts with " + fourcc_text(top[0].type) + (top.size() > 1 ? ", " + fourcc_text(top[1].type) : ""));
  // 'cmfc' = CMAF structural brand; 'cmf2' = its stricter successor.
  add("brand", ftyp && (has_brand(*ftyp, fourcc("cmfc")) || has_brand(*ftyp, fourcc("cmf2"))),
      "ftyp declares CMAF (brand cmfc or cmf2)", ftyp ? brands_text(*ftyp) : "no ftyp");
  add("one-track", traks == 1, "a CMAF track file holds exactly one track",
      std::to_string(traks) + " trak box(es) in moov");
  add("mvex", mvex && trexs == traks, "moov has mvex with one trex per track",
      !mvex ? "no mvex: this is not a fragmented MP4" : std::to_string(trexs) + " trex for " + std::to_string(traks) + " track(s)");

  const Track& t = (*tracks)[0];
  size_t in_moov = 0;
  for (const Sample& s : t.samples) in_moov += s.fragment == 0;
  add("empty-tables", in_moov == 0, "the header holds no samples (stts, stsc, stsz, stco are empty)",
      std::to_string(in_moov) + " sample(s) described in moov");
  if (t.handler == fourcc("vide"))
    add("codec", (t.codec == fourcc("avc1") || t.codec == fourcc("avc3")) && t.avc.has_value(),
        "an H.264 track has an avc1 / avc3 sample entry with avcC",
        "sample entry '" + fourcc_text(t.codec) + "'" + (t.avc ? ", " + codec_string(*t.avc) : ", no avcC"));

  // ------------------------------------------------------------- every moof
  PerFragment one_traf, base, tfdt, one_run, placed, key_start, continuous, durations, nal;
  bool in_fragment = false;
  for (const Fragment& f : t.fragments) {
    one_traf.check(f.tracks_in_moof == 1, f, std::to_string(f.tracks_in_moof) + " traf boxes");
    base.check((f.tfhd_flags & kTfhdDefaultBaseIsMoof) && !(f.tfhd_flags & kTfhdBaseDataOffset), f,
               "tfhd flags " + std::to_string(f.tfhd_flags) + (f.tfhd_flags & kTfhdBaseDataOffset ? ": absolute base_data_offset" : ": default-base-is-moof not set"));
    tfdt.check(f.has_tfdt, f, "no tfdt");
    one_run.check(f.runs == 1 && f.data_offset_in_every_run, f,
                  f.runs != 1 ? std::to_string(f.runs) + " trun boxes" : "trun without data offset");

    // The mdat must follow its moof directly, and the frames must fill it:
    // first frame at its first byte, last frame ending at its last.
    const TopBox* mdat = nullptr;
    for (size_t i = 0; i + 1 < top.size(); i++)
      if (top[i].offset == f.moof_offset && top[i + 1].type == fourcc("mdat")) mdat = &top[i + 1];
    if (!mdat) {
      placed.check(false, f, "no mdat right after the moof");
    } else if (f.sample_count == 0) {
      placed.check(false, f, "no frames");
    } else {
      const Sample& first = t.samples[f.first_sample];
      const Sample& last = t.samples[f.first_sample + f.sample_count - 1];
      bool fills = first.offset == mdat->payload && last.offset + last.size == mdat->end;
      placed.check(fills, f, "frames occupy " + std::to_string(first.offset) + "–" + std::to_string(last.offset + last.size) +
                                 ", the mdat payload is " + std::to_string(mdat->payload) + "–" + std::to_string(mdat->end));
    }

    // A moof that starts with a keyframe begins a FRAGMENT. One that does not
    // is a later CHUNK of the fragment before it — legal, but only after one.
    bool key = f.sample_count > 0 && t.samples[f.first_sample].keyframe;
    if (key) report.fragments++, in_fragment = true;
    else if (in_fragment) report.chunks++;
    key_start.check(key || in_fragment, f, "the first frame is not a keyframe, and no fragment precedes it");

    // Decode times continue: this tfdt = the previous tfdt + the previous frames' durations.
    if (&f != &t.fragments[0]) {
      int64_t gap = int64_t(f.decode_time - f.expected_time);
      char ms[32];
      std::snprintf(ms, sizeof ms, "%.3f", double(gap) * 1000.0 / t.timescale);
      continuous.check(gap == 0, f,
                       "tfdt " + std::to_string(f.decode_time) + ", but the previous one ended at " + std::to_string(f.expected_time) +
                           " (" + (gap > 0 ? "a gap of " : "an overlap of ") + std::to_string(gap > 0 ? gap : -gap) + " ticks = " + ms + " ms)");
    }

    bool nonzero = true, lengths = true;
    for (size_t i = f.first_sample; i < f.first_sample + f.sample_count; i++) {
      const Sample& s = t.samples[i];
      if (s.duration == 0) nonzero = false;
      if (t.avc) {  // the NAL lengths must fill the frame exactly
        Bytes scratch;
        if (!append_annex_b(*t.avc, data + s.offset, s.size, false, scratch)) lengths = false;
      }
    }
    durations.check(nonzero, f, "a frame with duration 0");
    if (t.avc) nal.check(lengths, f, "NAL unit lengths do not fill a frame");
  }

  if (t.fragments.empty()) {
    note("fragments", "media", "a header only: no moof to check");
  } else {
    add("one-traf", one_traf.bad == 0, "every moof holds one traf (one track)", one_traf.detail());
    add("base-is-moof", base.bad == 0, "tfhd: default-base-is-moof set, no absolute base_data_offset", base.detail());
    add("tfdt", tfdt.bad == 0, "every traf has a tfdt (decode time)", tfdt.detail());
    add("one-trun", one_run.bad == 0, "every traf has exactly one trun, with a data offset", one_run.detail());
    add("mdat", placed.bad == 0, "the mdat follows its moof and holds exactly that moof's frames", placed.detail());
    add("keyframe", key_start.bad == 0, "every fragment starts with a keyframe", key_start.detail());
    if (continuous.total > 0)
      add("continuous", continuous.bad == 0, "decode times continue from one moof to the next", continuous.detail());
    add("durations", durations.bad == 0, "every frame has a duration", durations.detail());
    if (t.avc) add("nal-lengths", nal.bad == 0, "every frame is whole NAL units behind length fields", nal.detail());
    note("fragments", "CMAF fragments and chunks",
         std::to_string(report.fragments) + " fragment(s), " + std::to_string(report.chunks) + " further chunk(s)");
  }

  check_indexes(data, size, top, t, report);

  // ------------------------------------------------------------- other boxes
  if (styps > 0) note("styp", "segments start with styp", std::to_string(styps) + " styp box(es); first: " + (styp ? brands_text(*styp) : "unreadable"));
  else if (!t.fragments.empty()) note("styp", "segments start with styp", "none (optional)");
  std::string others;
  for (const TopBox& b : top) {
    bool known = b.type == fourcc("ftyp") || b.type == fourcc("moov") || b.type == fourcc("moof") || b.type == fourcc("mdat") ||
                 b.type == fourcc("styp") || b.type == fourcc("sidx");  // sidx: checked above
    std::string name = fourcc_text(b.type);
    if (!known && others.find(name) == std::string::npos) others += (others.empty() ? "" : " ") + name;
  }
  if (!others.empty())
    note("other-boxes", "other top-level boxes",
         others + (others.find("mfra") != std::string::npos ? "  (mfra indexes a whole FILE: no use to a player that gets segments)" : ""));

  return report;
}

}  // namespace wr::mp4
