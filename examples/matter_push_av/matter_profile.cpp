// matter_profile.cpp — Step C1.20b: Matter's Push AV as a recorder profile. See matter_profile.h.

#include "matter_profile.h"

#include <memory>

namespace matter_push_av {

namespace {

class TransportProducer : public wr::ingest::Producer {
 public:
  struct Numbers {
    uint64_t next = 1;
    std::function<void(uint64_t)> on_next;
  };
  TransportProducer(const TransportConfig& c, wr::ingest::UploadSink& sink, std::shared_ptr<Numbers> numbers)
      : transport_(c, sink), reference_(c.reference_server), numbers_(std::move(numbers)) {}
  bool start(uint64_t t, int64_t utc, std::string* error) override { return transport_.start(t, utc, error); }
  bool push(size_t track, const uint8_t* s, size_t n, uint64_t t, bool key, int64_t utc, std::string* error,
            bool contiguous) override {
    return transport_.push(track, s, n, t, key, utc, error, contiguous);
  }
  bool finish(uint64_t t, int64_t utc, std::string* error) override {
    const bool ok = transport_.finish(t, utc, error);
    // The next clip continues the numbering (a clip may have split into several sessions).
    numbers_->next = transport_.session_number() + 1;
    if (numbers_->on_next) numbers_->on_next(numbers_->next);
    return ok;
  }
  bool abort(const std::function<bool(const std::string&)>& arrived, int64_t utc, size_t* kept,
             std::string* error) override {
    const bool ok = transport_.abort(arrived, utc, kept, error);
    numbers_->next = transport_.session_number() + 1;  // the aborted session's number is used
    if (numbers_->on_next) numbers_->on_next(numbers_->next);
    return ok;
  }
  const std::vector<std::string>& problems() const override { return transport_.problems(); }
  bool replace_lost(const std::string& path, std::string* error) override { return transport_.replace_lost(path, error); }
  // Matter builds on DASH-IF ingest and says nothing about retries (its upload order, S:142, is
  // the normal flow): DASH-IF's resend rules by default. The reference server refuses an init
  // segment after the track's segments started and a segment number it has seen — for it alone
  // (reference_server), neither resend. Resending what a lost connection or a 5xx cut short
  // stays allowed either way.
  wr::ingest::UploadRules upload_rules() const override {
    return reference_? wr::ingest::UploadRules{false, false} : wr::ingest::UploadRules{};
  }

 private:
  Transport transport_;
  bool reference_;
  std::shared_ptr<Numbers> numbers_;
};

}  // namespace

wr::ingest::ProducerFactory producer_factory(const TransportConfig& base, std::function<void(uint64_t)> on_next_session,
                                             std::function<uint64_t()> session_for_clip) {
  auto numbers = std::make_shared<TransportProducer::Numbers>();
  numbers->next = base.session_number;
  numbers->on_next = std::move(on_next_session);
  return [base, numbers, session_for_clip](const std::vector<wr::ingest::TrackConfig>& tracks, wr::ingest::UploadSink& sink,
                                           uint64_t, std::string* error) -> std::unique_ptr<wr::ingest::Producer> {
    TransportConfig c = base;
    if (session_for_clip) numbers->next = session_for_clip();
    c.session_number = numbers->next;
    c.video.clear();
    for (const auto& t : tracks) c.video.push_back(VideoStream{t.id, t});
    if (!Transport::validate(c, error)) return nullptr;
    return std::make_unique<TransportProducer>(c, sink, numbers);
  };
}

}  // namespace matter_push_av

extern "C" const void* cmr_matter_profile(int interface, uint32_t segment_ms, uint32_t chunk_ms, int reference_server) {
  matter_push_av::TransportConfig c;
  c.options.interface = interface == 1   ? matter_push_av::CmafInterface::interface2_dash
                        : interface == 2 ? matter_push_av::CmafInterface::interface2_hls
                                         : matter_push_av::CmafInterface::interface1;
  c.options.segment_duration_ms = uint16_t(segment_ms ? segment_ms : 4000);
  c.options.chunk_duration_ms = uint16_t(chunk_ms);
  c.reference_server = reference_server != 0;
  return new wr::ingest::ProducerFactory(matter_push_av::producer_factory(c));
}

extern "C" void cmr_matter_profile_free(const void* profile) { delete static_cast<const wr::ingest::ProducerFactory*>(profile); }
