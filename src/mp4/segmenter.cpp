// segmenter.cpp — Step C1.10: segments and chunks. See segmenter.h.

#include "mp4/segmenter.h"

#include "mp4/box_writer.h"

namespace wr::mp4 {

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

}  // namespace

bool Segmenter::validate(const SegmenterConfig& c, std::string* error) {
  if (c.track_id == 0 || c.timescale == 0) return fail(error, "track id and timescale must not be 0");
  if (c.segment_ms < 500 || c.segment_ms > 65500) return fail(error, "SegmentDuration must be 500 to 65500 ms");
  if (c.chunk_ms > c.segment_ms / 2) return fail(error, "ChunkDuration must be at most SegmentDuration / 2");
  // A timescale too coarse to count a segment (or a chunk) in whole ticks is useless — and
  // would divide by zero below.
  if (uint64_t(c.segment_ms) * c.timescale / 1000 == 0 || (c.chunk_ms && uint64_t(c.chunk_ms) * c.timescale / 1000 == 0))
    return fail(error, "the timescale is too coarse for these durations: a segment or chunk would be 0 ticks");
  return true;
}

Segmenter::Segmenter(const SegmenterConfig& config, SegmentSink& sink)
    : config_(config),
      sink_(sink),
      chunk_(config.track_id),
      segment_ticks_(uint64_t(config.segment_ms) * config.timescale / 1000),
      chunk_ticks_(uint64_t(config.chunk_ms) * config.timescale / 1000),
      tolerance_(segment_ticks_ / 20) {}

void Segmenter::emit(const uint8_t* data, size_t size) {
  sink_.on_bytes(data, size);
  segment_.bytes += size;
}

bool Segmenter::close_chunk(uint64_t end_time, std::string* error) {
  header_.clear();
  uint32_t frames = uint32_t(chunk_.frames());
  if (!chunk_.finish_header(sequence_ + 1, end_time, header_, error)) return false;
  sequence_++;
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
    if (keyframe && time + tolerance_ >= boundary_) {
      // The segment's grid point has come (or nearly) and here is a keyframe: this frame starts the next one.
      if (!close_chunk(time, error)) return false;
      end_segment(time);
      number = segment_.number + 1;
      new_segment = true;
    } else if (chunk_ticks_ != 0 && !chunk_.empty() && time >= next_chunk_at_) {
      // A chunk boundary. Not in the last half chunk before the segment is due:
      // those frames stay in the last chunk rather than forming a tiny one.
      bool segment_due_soon = time + chunk_ticks_ / 2 >= boundary_ && time <= boundary_ + tolerance_;
      if (!segment_due_soon) {
        if (!close_chunk(time, error)) return false;
        while (next_chunk_at_ <= time) next_chunk_at_ += chunk_ticks_;
      }
    }
  }

  if (new_segment) {
    if (!started_) grid_start_ = time;
    // The next grid point after this segment's start. A start that is already within the
    // allowance of a grid point (a keyframe that came a little early) counts as on it.
    boundary_ = grid_start_ + segment_ticks_ * ((time - grid_start_ + tolerance_) / segment_ticks_ + 1);
    started_ = true;
    segment_ = SegmentInfo();
    segment_.number = number;
    // The slot this segment starts in: the nearest grid point at or before its start, allowing
    // for a keyframe that came a little early. Every slot passed without a segment starting in it
    // puts the numbers one further behind the slots.
    segment_.slot = (time - grid_start_ + tolerance_) / segment_ticks_;
    skipped_ = segment_.slot - (number - config_.first_segment);
    segment_.start = time;
    next_chunk_at_ = time + chunk_ticks_;
    sink_.on_segment_start(number, time);
    if (config_.styp) {
      // styp: "segment type" — ftyp's counterpart at the start of a media segment.
      // msdh = a DASH media segment; cmfs = a CMAF segment.
      header_.clear();
      BoxWriter w(header_);
      {
        auto styp = w.box("styp");
        w.type("msdh");
        w.u32(0);
        w.type("msdh");
        w.type("cmfs");
      }
      emit(header_.data(), header_.size());
    }
  }

  if (!chunk_.add(sample, size, time, keyframe, error)) return false;
  last_time_ = time;
  if (chunk_.media_bytes() > peak_) peak_ = chunk_.media_bytes();
  return true;
}

bool Segmenter::finish(uint64_t end_time, std::string* error) {
  if (!started_) return fail(error, "nothing was recorded");
  if (!close_chunk(end_time, error)) return false;
  end_segment(end_time);
  started_ = false;
  return true;
}

}  // namespace wr::mp4
