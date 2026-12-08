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
  // One frame of `track` (an MP4 sample: 4-byte lengths before NAL units).
  virtual bool push(size_t track, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, int64_t utc_ms,
                    std::string* error) = 0;
  // The end: the last segment (lmsg) and the closing manifests.
  virtual bool finish(uint64_t end_time, int64_t utc_ms, std::string* error) = 0;
  // What went wrong without stopping (gaps, drift), oldest first.
  virtual const std::vector<std::string>& problems() const = 0;
  // The protocol's rules for resending (ingest.h: UploadRules). DASH-IF's by default.
  virtual UploadRules upload_rules() const { return {}; }
};

// Made when the recorder knows every track (its parameter sets come with the first keyframe).
using ProducerFactory =
    std::function<std::unique_ptr<Producer>(const std::vector<TrackConfig>& tracks, UploadSink& sink, std::string* error)>;

// The generic profile: one IngestSession with these settings.
ProducerFactory session_producer(const IngestConfig& config);

}  // namespace wr::ingest
