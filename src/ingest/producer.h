// producer.h — Step C1.20b: what the recorder drives — "something that turns
// frames into uploads". The generic one is an IngestSession (DASH-IF Live
// Media Ingest); a profile brings its own (Matter's Transport: sessions and
// Matter's names, examples/matter_push_av/matter_profile.h). The library
// never names a profile: it only calls a ProducerFactory.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ingest/ingest.h"

namespace wr::ingest {

class Producer {
 public:
  virtual ~Producer() = default;
  // The first frame's decode time and its UTC time (ms since 1970).
  virtual bool start(uint64_t first_decode_time, int64_t utc_ms, std::string* error) = 0;
  // One frame of `track` (an MP4 sample: 4-byte lengths before NAL units). `contiguous`: the source
  // says no frame is missing before it (IngestSession::push).
  virtual bool push(size_t track, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, int64_t utc_ms,
                    std::string* error, bool contiguous) = 0;
  // The end: the last segment (lmsg) and the closing manifests.
  virtual bool finish(uint64_t end_time, int64_t utc_ms, std::string* error) = 0;
  // C1.23b: stop NOW (Matter: Inactive) — after the uploader cancelled what it held. No last
  // segment; the closing manifests name only what `arrived` says the receiver has (IngestSession::
  // abort). `kept`: segments named (first track).
  virtual bool abort(const std::function<bool(const std::string& path)>& arrived, int64_t utc_ms, size_t* kept,
                     std::string* error) = 0;
  // What went wrong without stopping (gaps, drift), oldest first.
  virtual const std::vector<std::string>& problems() const = 0;
  // C1.23a: replace a segment the uploader gave up with filler of the same number and span
  // (IngestSession::replace_lost). False (and why) if it cannot.
  virtual bool replace_lost(const std::string& path, std::string* error) {
    (void)path;
    if (error) *error = "this producer cannot replace segments";
    return false;
  }
  // The protocol's rules for resending (ingest.h: UploadRules). DASH-IF's by default.
  virtual UploadRules upload_rules() const { return {}; }
};

// Made when a clip begins (C1.22): the recorder knows every track then (parameter sets come with
// the first keyframe). `clip` counts the recorder's clips from 1.
using ProducerFactory = std::function<std::unique_ptr<Producer>(const std::vector<TrackConfig>& tracks, UploadSink& sink,
                                                                uint64_t clip, std::string* error)>;

// The generic profile: one IngestSession per clip with these settings. `clip_folders`: each clip
// in its own folder below the publishing point ("clip_1/", "clip_2/" ...); without it every clip
// uses the same names, and a later clip replaces the files of an earlier one.
ProducerFactory session_producer(const IngestConfig& config, bool clip_folders = false);

}  // namespace wr::ingest
