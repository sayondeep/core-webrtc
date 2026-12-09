// segmenter.cpp — Steps C1.10 (segments and chunks) and C1.15c (prft, cmfl, a grid from an origin). See segmenter.h.

#include "mp4/segmenter.h"

#include <algorithm>
#include <initializer_list>
#include <vector>

#include "mp4/box_writer.h"

namespace wr::mp4 {

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

// The 70 years from 1900 (NTP's epoch) to 1970 (Unix's), 17 of them leap years.
constexpr uint64_t kNtpUnixOffset = 2208988800;

// A styp box: brands, in the order given (the first one is the major brand).
void write_styp(Bytes& out, const std::vector<const char*>& brands) {
  BoxWriter w(out);
  auto styp = w.box("styp");
  bool major = true;
  for (const char* b : brands) {
    w.bytes(reinterpret_cast<const uint8_t*>(b), 4);
    if (major) w.u32(0);  // minor_version, after the major brand
    major = false;
  }
}

// A sidx box (version 1) for ONE subsegment: the fragment after it.
//   earliest presentation time   the first frame's time (no reordering here: = its decode time)
//   first_offset                 bytes between the sidx's end and the subsegment (0: the moof follows)
//   referenced_size              the subsegment's bytes: moof + mdat
//   subsegment_duration          its duration, in the track's timescale
//   starts_with_SAP, SAP_type 1  it starts with a keyframe (an IDR picture: SAP type 1)
void write_sidx(Bytes& out, uint32_t track_id, uint32_t timescale, uint64_t earliest, uint64_t first_offset,
                uint32_t referenced_size, uint32_t duration) {
  BoxWriter w(out);
  auto sidx = w.full_box("sidx", 1, 0);
  w.u32(track_id);      // reference_ID: the track the times are about
  w.u32(timescale);
  w.u64(earliest);      // earliest_presentation_time
  w.u64(first_offset);
  w.u16(0);             // reserved
  w.u16(1);             // reference_count
  w.u32(referenced_size & 0x7fffffffu);  // reference_type 0 (media), referenced_size (31 bits)
  w.u32(duration);      // subsegment_duration
  w.u32(0x90000000u);   // starts_with_SAP 1, SAP_type 1, SAP_delta_time 0
}

}  // namespace

uint64_t ntp_timestamp(int64_t unix_us) {
  if (unix_us < 0) unix_us = 0;
  const uint64_t seconds = uint64_t(unix_us / 1000000) + kNtpUnixOffset;
  const uint64_t fraction = (uint64_t(unix_us % 1000000) << 32) / 1000000;  // of 2^32
  return seconds << 32 | fraction;
}

bool add_segment_brand(Bytes& segment, const char (&brand)[5], std::string* error) {
  // styp: size (4), 'styp', major brand (4), minor version (4), compatible brands (4 each).
  if (segment.size() < 16 || segment[4] != 's' || segment[5] != 't' || segment[6] != 'y' || segment[7] != 'p')
    return fail(error, "the segment does not start with a styp box");
  const uint32_t size = uint32_t(segment[0]) << 24 | uint32_t(segment[1]) << 16 | uint32_t(segment[2]) << 8 | segment[3];
  if (size < 16 || size % 4 != 0 || size > segment.size()) return fail(error, "the segment's styp box is broken");
  for (uint32_t pos = 16; pos < size; pos += 4)
    if (std::equal(brand, brand + 4, segment.begin() + pos)) return true;
  segment.insert(segment.begin() + size, brand, brand + 4);
  const uint32_t grown = size + 4;
  for (int i = 0; i < 4; i++) segment[size_t(i)] = uint8_t(grown >> (24 - 8 * i));
  return true;
}

uint64_t Segmenter::first_number(const SegmenterConfig& c, uint64_t first_time) {
  if (!c.grid_origin || first_time < *c.grid_origin) return c.first_segment;
  const uint64_t ticks = uint64_t(c.segment_ms) * c.timescale / 1000;
  if (ticks == 0) return c.first_segment;
  return c.first_segment + (first_time - *c.grid_origin + early_ticks(c, ticks)) / ticks;
}

// How early a keyframe may come and still count as on its grid point (SegmenterConfig::early_keyframe_ms).
uint64_t Segmenter::early_ticks(const SegmenterConfig& c, uint64_t segment_ticks) {
  return c.early_keyframe_ms ? std::min(uint64_t(c.early_keyframe_ms) * c.timescale / 1000, segment_ticks / 2) : segment_ticks / 20;
}

bool Segmenter::validate(const SegmenterConfig& c, std::string* error) {
  if (c.track_id == 0 || c.timescale == 0) return fail(error, "track id and timescale must not be 0");
  if (c.segment_ms < 500 || c.segment_ms > 65500) return fail(error, "SegmentDuration must be 500 to 65500 ms");
  if (c.chunk_ms > c.segment_ms / 2) return fail(error, "ChunkDuration must be at most SegmentDuration / 2");
  // A timescale too coarse to count a segment (or a chunk) in whole ticks is useless — and
  // would divide by zero below.
  if (uint64_t(c.segment_ms) * c.timescale / 1000 == 0 || (c.chunk_ms && uint64_t(c.chunk_ms) * c.timescale / 1000 == 0))
    return fail(error, "the timescale is too coarse for these durations: a segment or chunk would be 0 ticks");
  if (c.prft && c.prft->unix_us < 0) return fail(error, "prft: a wall-clock time before 1970");
  if (c.chunk_styp && !c.styp) return fail(error, "a chunk's styp needs segments that start with styp");
  return true;
}

Segmenter::Segmenter(const SegmenterConfig& config, SegmentSink& sink)
    : config_(config),
      sink_(sink),
      chunk_(config.track_id),
      segment_ticks_(uint64_t(config.segment_ms) * config.timescale / 1000),
      chunk_ticks_(uint64_t(config.chunk_ms) * config.timescale / 1000),
      tolerance_(early_ticks(config, segment_ticks_)) {}

void Segmenter::emit(const uint8_t* data, size_t size) {
  sink_.on_bytes(data, size);
  segment_.bytes += size;
}

// The wall-clock time of media time `t`, counted from the one pair of times in
// the config, then as prft: 32 bytes.
void Segmenter::write_prft(Bytes& out, uint64_t t) const {
  const SegmenterConfig::WallClock& a = *config_.prft;
  const uint64_t ts = config_.timescale;
  const bool before = t < a.media_time;
  const uint64_t d = before ? a.media_time - t : t - a.media_time;
  // Whole seconds and the rest apart: an epoch timeline at 90 kHz is ~1.6e14 ticks,
  // which times 10^6 no longer fits 64 bits.
  const int64_t us = int64_t(d / ts * 1000000 + d % ts * 1000000 / ts);
  BoxWriter w(out);
  auto prft = w.full_box("prft", 1, config_.prft_flags);
  w.u32(config_.track_id);                                    // reference_track_ID
  w.u64(ntp_timestamp(before ? a.unix_us - us : a.unix_us + us));  // ntp_timestamp
  w.u64(t);                                                   // media_time (version 1: 64 bits)
}

bool Segmenter::close_chunk(uint64_t end_time, bool last, std::string* error) {
  header_.clear();
  // In front of the moof: the segment's styp (with its first moof — C1.18b), or a later
  // chunk's styp (cmfl); then the prft about this moof. With last_brand_in_band, the
  // recording's last chunk says lmsg in whichever styp it has.
  const bool lmsg = last && config_.last_brand_in_band;
  // C1.25c: an unchunked segment is this one chunk, whole: it gets its index (see index).
  const bool index = config_.index && chunk_ticks_ == 0 && segment_.chunks == 0;
  size_t index_at = 0;
  if (styp_pending_) {
    std::vector<const char*> brands = {"msdh", "msdh", "cmfs"};
    if (index) brands.push_back("msix");  // a DASH media segment WITH an index
    for (const std::string& b : brands_) brands.push_back(b.c_str());
    if (lmsg) brands.push_back("lmsg");
    write_styp(header_, brands);
    styp_pending_ = false;
  } else if (config_.chunk_styp && segment_.chunks > 0) {
    std::vector<const char*> brands = {"cmfl", "cmfl"};
    if (lmsg) brands.push_back("lmsg");
    write_styp(header_, brands);
  }
  if (config_.prft) write_prft(header_, chunk_.first_time());
  const size_t moof_at = header_.size();
  index_at = moof_at;  // the index goes right before the moof (after styp and prft)
  uint32_t frames = uint32_t(chunk_.frames());
  const uint64_t first_time = chunk_.first_time();
  if (!chunk_.finish_header(sequence_ + 1, end_time, header_, error)) return false;
  sequence_++;
  if (index) {
    const uint64_t referenced = (header_.size() - moof_at) + chunk_.media().size();  // moof + mdat
    if (referenced > 0x7fffffffu) return fail(error, "a segment too large for its index (2 GB)");
    Bytes sidx;
    write_sidx(sidx, config_.track_id, config_.timescale, first_time, 0, uint32_t(referenced),
               uint32_t(end_time - first_time));
    header_.insert(header_.begin() + std::ptrdiff_t(index_at), sidx.begin(), sidx.end());
  }
  emit(header_.data(), header_.size());                    // moof + the mdat header
  emit(chunk_.media().data(), chunk_.media().size());      // the frames, straight from the chunk's buffer
  chunk_.clear();
  segment_.chunks++;
  segment_.frames += frames;
  return true;
}

void Segmenter::end_segment(uint64_t end_time) {
  segment_.duration = end_time - segment_.start;
  sink_.on_segment_end(segment_);
}

bool Segmenter::push(const uint8_t* sample, size_t size, uint64_t time, bool keyframe, std::string* error) {
  if (!validate(config_, error)) return false;
  bool new_segment = false;
  uint64_t number = config_.first_segment;

  if (!started_) {
    if (!keyframe) return fail(error, "a recording must start with a keyframe");
    new_segment = true;
  } else {
    if (time <= last_time_)
      return fail(error, "decode time " + std::to_string(time) + " does not come after " + std::to_string(last_time_));
    if (keyframe && due(time)) {
      // The segment's grid point has come (or nearly) and here is a keyframe: this frame starts the next one.
      if (!close_chunk(time, false, error)) return false;
      end_segment(time);
      number = segment_.number + 1;
      new_segment = true;
    } else if (chunk_ticks_ != 0 && !chunk_.empty() && time >= next_chunk_at_) {
      // A chunk boundary. Not in the last half chunk before the segment is due:
      // those frames stay in the last chunk rather than forming a tiny one.
      bool segment_due_soon = time + chunk_ticks_ / 2 >= boundary_ && time <= boundary_ + tolerance_;
      if (!segment_due_soon) {
        if (!close_chunk(time, false, error)) return false;
        while (next_chunk_at_ <= time) next_chunk_at_ += chunk_ticks_;
      }
    }
  }

  if (new_segment) {
    if (!started_) {
      grid_start_ = config_.grid_origin ? *config_.grid_origin : time;
      if (time < grid_start_) return fail(error, "the first frame comes before the grid's origin");
    }
    // The slot this segment starts in: the nearest grid point at or before its start, allowing
    // for a keyframe that came a little early. Every slot passed without a segment starting in it
    // puts the numbers one further behind the slots.
    const uint64_t slot = (time - grid_start_ + tolerance_) / segment_ticks_;
    if (!started_) {
      // A grid of its own starts with slot 0; a given origin numbers the first segment by its slot.
      number = first_number(config_, time);
      first_slot_ = slot;
      first_number_ = number;
    }
    // The next grid point after this segment's start (a start within the allowance of a
    // grid point counts as on it).
    boundary_ = grid_start_ + segment_ticks_ * (slot + 1);
    started_ = true;
    segment_ = SegmentInfo();
    segment_.number = number;
    segment_.slot = slot;
    drift_ = int64_t(slot - first_slot_) - int64_t(number - first_number_);
    cut_ = false;
    segment_.start = time;
    next_chunk_at_ = time + chunk_ticks_;
    sink_.on_segment_start(number, time);
    // styp: "segment type" — ftyp's counterpart at the start of a media segment (msdh = a
    // DASH media segment; cmfs = a CMAF segment). Written with the segment's first moof
    // (C1.18b): no byte of a segment leaves before that anyway, and until then brands can
    // still be added (add_brand(): slat for filler).
    styp_pending_ = config_.styp;
    brands_.clear();
  }

  if (!chunk_.add(sample, size, time, keyframe, error)) return false;
  last_time_ = time;
  if (chunk_.media_bytes() > peak_) peak_ = chunk_.media_bytes();
  return true;
}

bool Segmenter::add_brand(const char (&brand)[5]) {
  if (!styp_pending_) return false;
  for (const std::string& b : brands_)
    if (b == brand) return true;
  brands_.push_back(brand);
  return true;
}

bool Segmenter::finish(uint64_t end_time, std::string* error) {
  if (!started_) return fail(error, "nothing was recorded");
  if (!close_chunk(end_time, true, error)) return false;
  segment_.last = true;
  end_segment(end_time);
  started_ = false;
  return true;
}

}  // namespace wr::mp4
