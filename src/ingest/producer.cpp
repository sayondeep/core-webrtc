// producer.cpp — Step C1.20b: the generic producer, an IngestSession. See producer.h.

#include "ingest/producer.h"

namespace wr::ingest {

namespace {

class SessionProducer : public Producer {
 public:
  SessionProducer(const IngestConfig& config, UploadSink& sink) : session_(config, sink) {}
  bool add(const TrackConfig& t, std::string* error) { return session_.add_track(t, error); }
  bool start(uint64_t t, int64_t utc, std::string* error) override { return session_.start(t, utc, error); }
  bool push(size_t track, const uint8_t* s, size_t n, uint64_t t, bool key, int64_t utc, std::string* error) override {
    return session_.push(track, s, n, t, key, utc, error);
  }
  bool finish(uint64_t t, int64_t utc, std::string* error) override { return session_.finish(t, utc, error); }
  const std::vector<std::string>& problems() const override { return session_.problems(); }

 private:
  IngestSession session_;
};

}  // namespace

ProducerFactory session_producer(const IngestConfig& config) {
  return [config](const std::vector<TrackConfig>& tracks, UploadSink& sink, std::string* error) -> std::unique_ptr<Producer> {
    if (!IngestSession::validate(config, error)) return nullptr;
    auto p = std::make_unique<SessionProducer>(config, sink);
    for (const TrackConfig& t : tracks)
      if (!p->add(t, error)) return nullptr;
    return p;
  };
}

}  // namespace wr::ingest
