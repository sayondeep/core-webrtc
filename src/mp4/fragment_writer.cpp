// fragment_writer.cpp — Step C1.9: moof + mdat. See fragment_writer.h.

#include "mp4/fragment_writer.h"

#include "mp4/box_writer.h"
#include "mp4/fragment.h"

namespace wr::mp4 {

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

// The two kinds of frame we write (see SampleFlags in fragment.h).
uint32_t flags_for(bool keyframe) {
  SampleFlags f;
  f.depends_on = keyframe ? 2 : 1;  // 2: on no other frame; 1: on others
  f.non_sync = !keyframe;
  return encode_sample_flags(f);    // 0x02000000 or 0x01010000 — the values Chrome writes
}

}  // namespace

bool FragmentWriter::add(const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, std::string* error) {
  if (size == 0) return fail(error, "an empty frame");
  if (size > 0xffffffffu || media_.size() + size > 0x7fffffffu) return fail(error, "fragment larger than 2 GB");
  if (!frames_.empty() && decode_time <= frames_.back().time)
    return fail(error, "decode time " + std::to_string(decode_time) + " does not come after " + std::to_string(frames_.back().time));
  frames_.push_back({decode_time, uint32_t(size), keyframe});
  media_.insert(media_.end(), sample, sample + size);
  return true;
}

bool FragmentWriter::finish(uint32_t sequence, uint64_t end_time, Bytes& out, std::string* error) {
  if (!finish_header(sequence, end_time, out, error)) return false;
  out.insert(out.end(), media_.begin(), media_.end());
  clear();
  return true;
}

void FragmentWriter::clear() {
  frames_.clear();
  media_.clear();
}

bool FragmentWriter::finish_header(uint32_t sequence, uint64_t end_time, Bytes& out, std::string* error) {
  if (frames_.empty()) return fail(error, "a fragment needs at least one frame");
  if (end_time <= frames_.back().time)
    return fail(error, "end time " + std::to_string(end_time) + " does not come after the last frame (" + std::to_string(frames_.back().time) + ")");

  // Durations: each frame lasts until the next one; the last until end_time.
  const size_t n = frames_.size();
  std::vector<uint32_t> durations(n);
  bool same_duration = true;
  for (size_t i = 0; i < n; i++) {
    uint64_t d = (i + 1 < n ? frames_[i + 1].time : end_time) - frames_[i].time;
    if (d > 0xffffffffu) return fail(error, "a frame lasts longer than 32 bits of ticks");
    durations[i] = uint32_t(d);
    if (durations[i] != durations[0]) same_duration = false;
  }

  // Flags: the common shape is "only the first frame may be a keyframe" —
  // then a default plus the first-sample-flags say it all. Anything else
  // (a keyframe in the middle) needs a flags column.
  bool later_keyframe = false;
  for (size_t i = 1; i < n; i++) later_keyframe |= frames_[i].keyframe;
  const bool first_is_key = frames_[0].keyframe;

  uint32_t tfhd_flags = kTfhdDefaultBaseIsMoof;
  if (same_duration) tfhd_flags |= kTfhdDefaultDuration;
  if (!later_keyframe) tfhd_flags |= kTfhdDefaultFlags;
  uint32_t trun_flags = kTrunDataOffset | kTrunSize;
  if (!same_duration) trun_flags |= kTrunDuration;
  if (later_keyframe) trun_flags |= kTrunFlags;
  else if (first_is_key) trun_flags |= kTrunFirstSampleFlags;

  const size_t moof_start = out.size();
  size_t data_offset_at = 0;
  BoxWriter w(out);
  {
    auto moof = w.box("moof");
    {
      auto mfhd = w.full_box("mfhd", 0, 0);
      w.u32(sequence);
    }
    {
      auto traf = w.box("traf");
      {
        auto tfhd = w.full_box("tfhd", 0, tfhd_flags);
        w.u32(track_id_);
        if (tfhd_flags & kTfhdDefaultDuration) w.u32(durations[0]);
        if (tfhd_flags & kTfhdDefaultFlags) w.u32(flags_for(false));  // "a P frame" unless said otherwise
      }
      {
        auto tfdt = w.full_box("tfdt", 1, 0);  // version 1: a 64-bit time (32 bits of 90 kHz last 13 hours)
        w.u64(frames_[0].time);
      }
      {
        // Version 1 (C1.15c): composition offsets would be signed. We write none (no B-frames),
        // so the bytes mean the same — but CMAF 3rd edition §9.2.1 asks video tracks for trun
        // version 1 OR version 0 with an edit list, and the DASH-IF Conformance Tool checks it.
        auto trun = w.full_box("trun", 1, trun_flags);
        w.u32(uint32_t(n));
        data_offset_at = w.position();
        w.u32(0);  // data offset: patched below
        if (trun_flags & kTrunFirstSampleFlags) w.u32(flags_for(true));
        for (size_t i = 0; i < n; i++) {
          if (trun_flags & kTrunDuration) w.u32(durations[i]);
          w.u32(frames_[i].size);
          if (trun_flags & kTrunFlags) w.u32(flags_for(frames_[i].keyframe));
        }
      }
    }
  }
  // From the first byte of the moof to the first frame: the whole moof, then the mdat's 8-byte header.
  w.put_u32_at(data_offset_at, uint32_t(out.size() - moof_start + 8));
  if (!w.ok()) return fail(error, "internal: boxes not balanced");
  // The mdat header by hand: its size covers the frames, which the caller appends.
  w.u32(uint32_t(8 + media_.size()));
  w.type("mdat");
  return true;
}

}  // namespace wr::mp4
