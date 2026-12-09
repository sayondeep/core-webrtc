// matter_push_av.cpp — Step C1.15e: Matter's settings and sessions. See matter_push_av.h.

#include "matter_push_av.h"

#include <utility>

#include "hls/playlist_writer.h"

namespace matter_push_av {

using wr::ingest::IngestConfig;
using wr::ingest::IngestSession;

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

}  // namespace

IngestConfig ingest_config(const ContainerOptions& o, uint64_t session_number) {
  IngestConfig c;
  c.interface = o.interface == CmafInterface::interface1        ? wr::ingest::Interface::cmaf
                : o.interface == CmafInterface::interface2_dash ? wr::ingest::Interface::dash
                                                                : wr::ingest::Interface::hls;
  c.method = wr::ingest::Method::put;                              // "PUT/POST" (S:71); the reference server takes PUT
  c.naming.prefix = "session_" + std::to_string(session_number) + "/";  // S:85
  c.naming.init = "$RepresentationID$/$RepresentationID$.init";    // S:156, 174
  c.naming.media = "$RepresentationID$/segment_$Number$.m4s";      // S:89-107
  c.naming.mpd = "index.mpd";                                      // S:151
  c.mpd_names_expanded = true;  // "video/video.init" in the MPD, as upstream's camera writes it: SmartThings matches names
  c.naming.multivariant = "index.m3u8";                            // S:169
  c.naming.media_playlist = "$RepresentationID$/index.m3u8";       // S:173
  c.segments.segment_ms = o.segment_duration_ms;
  c.segments.chunk_ms = o.chunk_duration_ms;
  c.segments.first_segment = kFirstSegment;                        // S:95
  c.cmaf_mpd = false;                                              // Interface-1: no manifest (S:276)
  c.manifest_updates = wr::ingest::ManifestUpdates::start_and_end; // S:148-180
  c.playlist_type = wr::hls::PlaylistType::event;                  // S:173: EVENT, no segments yet
  c.final_playlist_type = wr::hls::PlaylistType::event;            // S:180: every #EXTINF, ENDLIST last
  return c;
}

Transport::Transport(TransportConfig config, wr::ingest::UploadSink& sink) : config_(std::move(config)), sink_(sink) {}
Transport::~Transport() = default;

bool Transport::validate(const TransportConfig& c, std::string* error) {
  if (c.video.empty()) return fail(error, "no video stream");
  for (size_t i = 0; i < c.video.size(); i++) {
    const std::string& name = c.video[i].name;
    if (name.empty() || name.size() > 16) return fail(error, "stream name \"" + name + "\": 1 to 16 characters (VideoStreamName)");
    for (size_t j = 0; j < i; j++)
      if (c.video[j].name == name) return fail(error, "stream name \"" + name + "\" is used twice: track names SHALL be unique (S:137)");
  }
  if (c.session_number == 0) return fail(error, "SessionNumber starts at 1 (S:85)");
  if (c.options.interface == CmafInterface::interface2_dash && c.video.size() > 1)
    return fail(error, "DASH with several tracks needs an MPD with several Representations: not written yet (with audio, C1.28)");
  if (c.max_session_ms == 0 || c.max_session_ms > 300000) return fail(error, "a session lasts at most five minutes (S:119-120)");
  // Segment numbers are uint16 and stay below 10000 (S:95): a session of five minutes at the
  // shortest segments must fit.
  const uint32_t ms = c.options.segment_duration_ms ? c.options.segment_duration_ms : 1;
  if (kFirstSegment + c.max_session_ms / ms + 2 > kLastSegment)
    return fail(error, "segment numbers would pass 9999 within one session");
  // Segment and chunk durations: the library's checks are Matter's limits (500-65500 ms, chunks at
  // most half a segment); keyframe interval against SegmentDuration: add_track() (S:1226).
  return IngestSession::validate(ingest_config(c.options, c.session_number), error);
}

bool Transport::open_session(uint64_t first_decode_time, int64_t utc_ms, std::string* error) {
  IngestConfig ic = ingest_config(config_.options, session_number_);
  ic.producer_times = config_.producer_times;
  ic.mark_chunks = config_.mark_chunks;
  ic.mark_last = config_.mark_last;
  ic.mark_filler = config_.mark_filler;
  ic.segments.early_keyframe_ms = config_.early_keyframe_ms;
  if (config_.upstream_style) {  // as upstream's Linux camera (FFmpeg) uploads them
    ic.segments.index = true;
    ic.mpd_mime_on_representation = true;
    ic.mpd_final_nominal = config_.upstream_nominal;
  }
  if (config_.reference_server) {  // the reference server's older HLS rule (C1.15f)
    ic.playlist_type = wr::hls::PlaylistType::none;
    ic.final_playlist_type = wr::hls::PlaylistType::vod;
  }
  if (config_.options.interface == CmafInterface::interface2_hls) {
    // S:179: every HLS segment carries its #EXTINF duration, as #EXTINF writes it ("4.00000").
    ic.on_segment = [](const wr::ingest::SegmentUpload& s, wr::ingest::Upload& u) {
      u.headers.push_back({"X-EXTINF-duration", wr::hls::format_duration(s.segment.duration, s.timescale)});
    };
  }
  session_ = std::make_unique<IngestSession>(ic, sink_);
  for (const VideoStream& v : config_.video) {
    wr::ingest::TrackConfig t = v.track;
    t.id = v.name;
    if (!session_->add_track(t, error)) return false;
  }
  if (!session_->start(first_decode_time, utc_ms, error)) return false;
  session_started_ms_ = utc_ms;
  sessions_++;
  new_session_ = false;
  return true;
}

bool Transport::close_session(uint64_t end_time, int64_t utc_ms, std::string* error) {
  const bool ok = session_->finish(end_time, utc_ms, error);
  for (const std::string& p : session_->problems()) problems_.push_back("session_" + std::to_string(session_number_) + ": " + p);
  session_.reset();
  return ok;
}

bool Transport::start(uint64_t first_decode_time, int64_t utc_ms, std::string* error) {
  if (session_ || sessions_) return fail(error, "start() twice");
  if (!validate(config_, error)) return false;
  session_number_ = config_.session_number;
  return open_session(first_decode_time, utc_ms, error);
}

bool Transport::push(size_t stream, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, int64_t utc_ms,
                     std::string* error, bool contiguous) {
  if (!session_) return fail(error, sessions_ ? "push() after finish()" : "push() before start()");
  // A new session (S:127): five minutes are over, or a trigger came — at a keyframe of the first
  // stream that starts a segment anyway, so every session is whole segments. (The other streams'
  // keyframes come at the same times; they go into the new session.)
  const bool due =
      new_session_ || (config_.split_by_time && utc_ms - session_started_ms_ >= int64_t(config_.max_session_ms));
  if (stream == 0 && keyframe && due && session_->segment_due(0, decode_time)) {
    if (!close_session(decode_time, utc_ms, error)) return false;
    session_number_++;
    if (!open_session(decode_time, utc_ms, error)) return false;
  }
  return session_->push(stream, sample, size, decode_time, keyframe, utc_ms, error, contiguous);
}

bool Transport::fill(size_t stream, uint64_t until, int64_t utc_ms, std::string* error) {
  if (!session_) return fail(error, sessions_ ? "fill() after finish()" : "fill() before start()");
  return session_->fill(stream, until, utc_ms, error);
}

bool Transport::finish(uint64_t end_time, int64_t utc_ms, std::string* error) {
  if (!session_) return fail(error, sessions_ ? "finish() twice" : "finish() before start()");
  return close_session(end_time, utc_ms, error);
}

bool Transport::abort(const std::function<bool(const std::string& path)>& arrived, int64_t utc_ms, size_t* kept,
                      std::string* error) {
  if (kept) *kept = 0;
  if (!session_) return fail(error, sessions_ ? "abort() after finish()" : "abort() before start()");
  const bool ok = session_->abort(arrived, utc_ms, kept, error);
  for (const std::string& p : session_->problems()) problems_.push_back("session_" + std::to_string(session_number_) + ": " + p);
  session_.reset();
  return ok;
}

}  // namespace matter_push_av
