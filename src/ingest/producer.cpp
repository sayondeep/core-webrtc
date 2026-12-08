// producer.cpp — Step C1.20b: the generic producer, an IngestSession. See producer.h.

#include "ingest/producer.h"

namespace wr::ingest {

namespace {

class SessionProducer : public Producer {
 public:
  SessionProducer(const IngestConfig& config, UploadSink& sink) : session_(config, sink) {}
  bool add(const TrackConfig& t, std::string* error) { return session_.add_track(t, error); }
  bool start(uint64_t t, int64_t utc, std::string* error) override { return session_.start(t, utc, error); }
  bool push(size_t track, const uint8_t* s, size_t n, uint64_t t, bool key, int64_t utc, std::string* error,
            bool contiguous) override {
    return session_.push(track, s, n, t, key, utc, error, contiguous);
  }
  bool finish(uint64_t t, int64_t utc, std::string* error) override { return session_.finish(t, utc, error); }
  bool abort(const std::function<bool(const std::string&)>& arrived, int64_t utc, size_t* kept,
             std::string* error) override {
    return session_.abort(arrived, utc, kept, error);
  }
  const std::vector<std::string>& problems() const override { return session_.problems(); }
  bool replace_lost(const std::string& path, std::string* error) override { return session_.replace_lost(path, error); }

 private:
  IngestSession session_;
};

}  // namespace

ProducerFactory session_producer(const IngestConfig& config, bool clip_folders) {
  return [config, clip_folders](const std::vector<TrackConfig>& tracks, UploadSink& sink, uint64_t clip,
                                std::string* error) -> std::unique_ptr<Producer> {
    IngestConfig c = config;
    if (clip_folders) c.naming.prefix = config.naming.prefix + "clip_" + std::to_string(clip) + "/";
    if (!IngestSession::validate(c, error)) return nullptr;
    auto p = std::make_unique<SessionProducer>(c, sink);
    for (const TrackConfig& t : tracks)
      if (!p->add(t, error)) return nullptr;
    return p;
  };
}

}  // namespace wr::ingest
