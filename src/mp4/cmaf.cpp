// cmaf.cpp — Step C1.5: the CMAF structure rules, one finding each. See cmaf.h.

#include "mp4/cmaf.h"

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

}  // namespace

std::optional<CmafReport> check_cmaf(const uint8_t* data, size_t size, std::string* error) {
  // ------------------------------------------------------------- the boxes
  struct Top {
    uint32_t type;
    uint64_t offset, payload, end;
  };
  std::vector<Top> top;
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
    const Top* mdat = nullptr;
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

  // ------------------------------------------------------------- other boxes
  if (styps > 0) note("styp", "segments start with styp", std::to_string(styps) + " styp box(es); first: " + (styp ? brands_text(*styp) : "unreadable"));
  else if (!t.fragments.empty()) note("styp", "segments start with styp", "none (optional)");
  std::string others;
  for (const Top& b : top) {
    bool known = b.type == fourcc("ftyp") || b.type == fourcc("moov") || b.type == fourcc("moof") || b.type == fourcc("mdat") ||
                 b.type == fourcc("styp");
    std::string name = fourcc_text(b.type);
    if (!known && others.find(name) == std::string::npos) others += (others.empty() ? "" : " ") + name;
  }
  if (!others.empty())
    note("other-boxes", "other top-level boxes",
         others + (others.find("mfra") != std::string::npos ? "  (mfra indexes a whole FILE: no use to a player that gets segments)" : ""));

  return report;
}

}  // namespace wr::mp4
