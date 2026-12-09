// ingest.cpp — Step C1.15b: DASH-IF Live Media Ingest, what to upload and when. See ingest.h.

#include "ingest/ingest.h"

#include <algorithm>
#include <optional>

#include "dash/mpd_writer.h"
#include "mp4/avc.h"
#include "mp4/filler.h"

namespace wr::ingest {

namespace {

// DASH-IF Ingest Table 6: the extensions a receiver knows, and their MIME types.
struct Extension {
  const char* ext;
  const char* type;
};
const Extension kExtensions[] = {
    {"cmfv", "video/mp4"},          {"cmfa", "audio/mp4"},         {"cmft", "application/mp4"},
    {"cmfm", "application/mp4"},    {"mp4", "video/mp4"},          {"m4v", "video/mp4"},
    {"m4a", "audio/mp4"},           {"m4s", "video/iso.segment"},  {"init", "video/mp4"},
    {"header", "video/mp4"},        {"key", "application/octet-stream"},
    {"mpd", "application/dash+xml"},
    {"m3u8", "application/vnd.apple.mpegurl"},  // Table 6 allows this or application/x-mpegURL
};

const char kNumber[] = "$Number$";

std::vector<std::string> split(const std::string& path) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (true) {
    size_t slash = path.find('/', start);
    parts.push_back(path.substr(start, slash - start));
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return parts;
}

// Letters, digits and "-._~" (RFC 3986 "unreserved"): a name that needs no
// escaping in a URL, a playlist line or an XML attribute.
bool unreserved(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
         c == '_' || c == '~';
}

bool all_digits(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

bool starts_with(const std::string& s, const std::string& head) { return s.compare(0, head.size(), head) == 0; }
bool ends_with(const std::string& s, const std::string& tail) {
  return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// A path a receiver can take as it is: unreserved characters in components
// separated by single slashes, no "." or ".." component, not absolute.
bool path_ok(const std::string& path, std::string* why) {
  if (path.empty()) return *why = "an empty path", false;
  for (const std::string& part : split(path)) {
    if (part.empty()) return *why = "\"" + path + "\": a leading, trailing or double '/'", false;
    if (part == "." || part == "..") return *why = "\"" + path + "\": '.' and '..' are not allowed", false;
    for (char c : part)
      if (!unreserved(c))
        return *why = "\"" + path + "\": only letters, digits and - . _ ~ are allowed between slashes", false;
  }
  return true;
}

bool check_template(const std::string& what, const std::string& name_template, bool needs_id, bool needs_number,
                    std::string* error) {
  int ids = 0, numbers = 0;
  for (size_t i = 0; i < name_template.size(); i++) {
    if (name_template[i] != '$') continue;
    size_t end = name_template.find('$', i + 1);
    if (end == std::string::npos) return *error = what + " \"" + name_template + "\": a '$' without its pair", false;
    std::string v = name_template.substr(i + 1, end - i - 1);
    if (v == "RepresentationID") ids++;
    else if (v == "Number") numbers++;
    else return *error = what + " \"" + name_template + "\": $" + v + "$ is not supported (only $RepresentationID$ and $Number$)", false;
    i = end;
  }
  if (needs_id && !ids) return *error = what + " \"" + name_template + "\" needs $RepresentationID$ (DASH-IF §6.2.16)", false;
  if (!needs_id && ids) return *error = what + " \"" + name_template + "\" is one file for all tracks: no $RepresentationID$", false;
  if (needs_number && numbers != 1) return *error = what + " \"" + name_template + "\" needs $Number$, once", false;
  if (!needs_number && numbers) return *error = what + " \"" + name_template + "\" names no segment: no $Number$", false;
  // The expanded form must be a path a receiver accepts, with an extension it knows.
  std::string sample = expand(name_template, "track", 1);
  if (!path_ok(sample, error)) return *error = what + ": " + *error, false;
  if (content_type_for(sample).empty())
    return *error = what + " \"" + name_template + "\": the extension is not in DASH-IF Table 6", false;
  return true;
}

bool id_ok(const std::string& id) {
  if (id.empty() || id == "." || id == "..") return false;
  for (char c : id)
    if (!unreserved(c) || c == '~') return false;
  return true;
}

uint64_t ceil_div(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

// The segment names of one track: everything before and after the number.
struct MediaPattern {
  std::string before, after;
  bool matches(const std::string& path) const {
    return path.size() > before.size() + after.size() && starts_with(path, before) && ends_with(path, after) &&
           all_digits(path.substr(before.size(), path.size() - before.size() - after.size()));
  }
};
MediaPattern media_pattern(const std::string& media_template, const std::string& id) {
  size_t at = media_template.find(kNumber);
  return {expand(media_template.substr(0, at), id, 0), expand(media_template.substr(at + sizeof kNumber - 1), id, 0)};
}
// Could two tracks' segment names ever be equal? Same text after the number,
// and the text before one is the other's followed by digits (or equal).
bool patterns_overlap(const MediaPattern& a, const MediaPattern& b) {
  if (a.after != b.after) return false;
  const MediaPattern& shorter = a.before.size() <= b.before.size() ? a : b;
  const MediaPattern& longer = a.before.size() <= b.before.size() ? b : a;
  if (!starts_with(longer.before, shorter.before)) return false;
  std::string rest = longer.before.substr(shorter.before.size());
  return rest.empty() || all_digits(rest);
}

}  // namespace

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

std::string content_type_for(const std::string& path) {
  size_t slash = path.rfind('/');
  size_t dot = path.rfind('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
  std::string ext = path.substr(dot + 1);
  for (char& c : ext)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  for (const Extension& e : kExtensions)
    if (ext == e.ext) return e.type;
  return "";
}

std::string relative_path(const std::string& from, const std::string& path) {
  std::vector<std::string> a = split(from), b = split(path);
  a.pop_back();  // the folder `from` is in
  size_t common = 0;
  while (common < a.size() && common + 1 < b.size() && a[common] == b[common]) common++;
  std::string out;
  for (size_t i = common; i < a.size(); i++) out += "../";
  for (size_t i = common; i < b.size(); i++) out += b[i] + (i + 1 < b.size() ? "/" : "");
  return out;
}

std::string expand(const std::string& name_template, const std::string& representation_id, uint64_t number) {
  std::string out;
  for (size_t i = 0; i < name_template.size(); i++) {
    char c = name_template[i];
    size_t end = c == '$' ? name_template.find('$', i + 1) : std::string::npos;
    if (end == std::string::npos) {
      out += c;
      continue;
    }
    std::string var = name_template.substr(i + 1, end - i - 1);
    if (var == "RepresentationID") out += representation_id;
    else if (var == "Number") out += std::to_string(number);
    else out += name_template.substr(i, end - i + 1);  // anything else stays (validate() refuses it)
    i = end;
  }
  return out;
}

std::string expand_id(const std::string& name_template, const std::string& representation_id) {
  static const std::string kId = "$RepresentationID$";
  std::string out = name_template;
  for (size_t at = out.find(kId); at != std::string::npos; at = out.find(kId, at + representation_id.size()))
    out.replace(at, kId.size(), representation_id);
  return out;
}

// ---------------------------------------------------------------------------
// The session
// ---------------------------------------------------------------------------

// Collects one segment's bytes as the segmenter makes them, and hands the
// whole segment on when it is complete. (Sending the chunks of a segment while
// it is still being recorded is HTTP's part: chunked transfer, C1.18.)
// Takes one segment's bytes as the segmenter makes them: collected and handed on
// whole when the segment is complete — or, streaming (C1.18b), passed on at once.
class IngestSession::Collector : public mp4::SegmentSink {
 public:
  Collector(IngestSession& session, Track& track, bool streaming) : session_(session), track_(track), streaming_(streaming) {}
  void on_segment_start(uint64_t number, uint64_t) override;
  void on_bytes(const uint8_t* data, size_t size) override {
    if (streaming_) session_.segment_bytes(track_, data, size);
    else bytes_.insert(bytes_.end(), data, data + size);
  }
  void on_segment_end(const mp4::SegmentInfo& info) override { session_.segment_complete(track_, info, std::move(bytes_), streaming_); }

 private:
  IngestSession& session_;
  Track& track_;
  bool streaming_;
  Bytes bytes_;
};

struct IngestSession::Track {
  TrackConfig config;
  // C1.15c2: input loss.
  std::optional<mp4::FillerFrames> filler;  // empty: this stream cannot get filler ...
  std::string no_filler;                    // ... and why
  uint64_t frame_ticks = 0;                 // between frames: from the frame rate, else as seen
  bool have_last = false;
  uint64_t last_time = 0;                   // decode time of the last frame (real or filler)
  bool segment_real = false;                // the current segment holds a real frame
  uint64_t upload_id = 0;                   // streaming: the segment being sent (0 = none)
  bool awaiting_keyframe = false;           // after filler: real frames wait for a keyframe
  Bytes init;
  std::string codecs;  // "avc1.42C01E"
  uint16_t width = 0, height = 0;
  std::string init_path, playlist_path;
  std::optional<hls::MediaPlaylistWriter> playlist;
  std::unique_ptr<Collector> collector;
  std::unique_ptr<mp4::Segmenter> segmenter;
  bool finishing = false;        // its last segment is being made
  bool final_sent = false;       // HLS: the playlist with ENDLIST went out
  bool playlist_sent = false;    // HLS: any playlist went out
  bool target_reported = false;  // HLS: a segment longer than the target was reported
  // C1.23a: the segment being made (streaming), and whether it was lost before it was complete —
  // then it is replaced as soon as it is (its duration is known only then).
  std::string current_path;
  bool replace_when_complete = false;
  // C1.23b: the numbers of the segments its manifest lists, in order (abort() keeps the run of them
  // the receiver accepted). 8 bytes a segment, like the manifest's own list.
  std::vector<uint64_t> listed;
};

void IngestSession::Collector::on_segment_start(uint64_t number, uint64_t) {
  bytes_.clear();
  track_.segment_real = false;  // until a real frame goes in
  if (streaming_) session_.segment_start(track_, number);
}

IngestSession::IngestSession(const IngestConfig& config, UploadSink& sink) : config_(config), sink_(sink) {}
IngestSession::~IngestSession() = default;

size_t IngestSession::tracks() const { return tracks_.size(); }

bool IngestSession::streaming() const {
  return config_.stream_segments && !config_.on_segment && sink_.streaming() != nullptr;
}

// Streaming (C1.18b): the segment's request starts with the segment.
void IngestSession::segment_start(Track& t, uint64_t number) {
  if (failed_) return;
  Upload head;
  head.method = config_.method;
  head.path = config_.naming.prefix + expand(config_.naming.media, t.config.id, number);
  head.content_type = content_type_for(head.path);
  t.current_path = head.path;
  t.replace_when_complete = false;
  std::string why;
  t.upload_id = sink_.streaming()->begin(std::move(head), &why);
  if (!t.upload_id) {
    failed_ = true;
    error_ = "upload failed: " + why;
  }
}

void IngestSession::segment_bytes(Track& t, const uint8_t* data, size_t size) {
  if (failed_ || !t.upload_id) return;
  std::string why;
  if (!sink_.streaming()->body(t.upload_id, data, size, &why)) {
    failed_ = true;
    error_ = "upload failed: " + why;
  }
}

bool IngestSession::segment_due(size_t track, uint64_t decode_time) const {
  return started_ && !finished_ && track < tracks_.size() && tracks_[track]->segmenter->due(decode_time);
}

bool IngestSession::fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

void IngestSession::problem(const std::string& text) {
  for (const std::string& p : problems_)
    if (p == text) return;
  problems_.push_back(text);
}

bool IngestSession::validate(const IngestConfig& c, std::string* error) {
  std::string why;
  std::string* e = error ? error : &why;
  if (!mp4::Segmenter::validate(c.segments, e)) return false;
  const Naming& n = c.naming;
  if (!n.prefix.empty() && n.prefix.back() != '/') return *e = "prefix \"" + n.prefix + "\" must end with '/'", false;
  if (!n.prefix.empty() && !path_ok(n.prefix.substr(0, n.prefix.size() - 1), e)) return *e = "prefix: " + *e, false;
  if (!check_template("CMAF header name", n.prefix + n.init, true, false, e)) return false;
  if (!check_template("segment name", n.prefix + n.media, true, true, e)) return false;
  if (c.interface == Interface::dash || (c.interface == Interface::cmaf && c.cmaf_mpd)) {
    if (!check_template("MPD name", n.prefix + n.mpd, false, false, e)) return false;
    if (content_type_for(n.mpd) != "application/dash+xml") return *e = "MPD name \"" + n.mpd + "\" must end in .mpd", false;
  }
  if (c.interface == Interface::hls) {
    if (!check_template("multivariant playlist name", n.prefix + n.multivariant, false, false, e)) return false;
    if (!check_template("media playlist name", n.prefix + n.media_playlist, true, false, e)) return false;
    if (content_type_for(n.multivariant) != "application/vnd.apple.mpegurl" ||
        content_type_for(n.media_playlist) != "application/vnd.apple.mpegurl")
      return *e = "HLS playlist names must end in .m3u8", false;
  }
  return true;
}

bool IngestSession::add_track(const TrackConfig& t, std::string* error) {
  if (started_) return fail(error, "add_track() after start()");
  if (!id_ok(t.id)) return fail(error, "track id \"" + t.id + "\": letters, digits and - . _ only");
  for (const auto& other : tracks_) {
    if (other->config.id == t.id) return fail(error, "track id \"" + t.id + "\" is used twice");
    if (other->config.video.track_id == t.video.track_id)
      return fail(error, "two tracks with MP4 track id " + std::to_string(t.video.track_id));
    if (other->config.video.timescale != t.video.timescale)
      return fail(error, "all tracks must share one timescale (for now: one clock for finish())");
  }
  // Segments end at keyframes: only an interval that divides SegmentDuration gives
  // segments of SegmentDuration — which the manifests promise.
  if (t.keyframe_interval_ms && config_.segments.segment_ms % t.keyframe_interval_ms != 0)
    return fail(error, "track \"" + t.id + "\": SegmentDuration " + std::to_string(config_.segments.segment_ms) +
                           " ms is not a multiple of the keyframe interval " + std::to_string(t.keyframe_interval_ms) + " ms");
  auto track = std::make_unique<Track>();
  track->config = t;
  // btrt (C1.15c): the bitrates the manifests state, unless the caller set its own.
  mp4::VideoTrackConfig video = t.video;
  if (!video.max_bitrate && !video.avg_bitrate && t.bandwidth) {
    video.max_bitrate = t.bandwidth;
    video.avg_bitrate = t.average_bitrate ? t.average_bitrate : t.bandwidth;
  }
  std::string why;
  if (!mp4::write_init_segment(video, track->init, &why)) return fail(error, "track \"" + t.id + "\": " + why);
  // The codec string and the picture size, for the manifests.
  Bytes avcc;
  mp4::write_avc_config(t.video.sps, t.video.pps, avcc);
  auto avc = mp4::read_avc_config(avcc.data(), avcc.size());
  auto sps = mp4::read_sps(t.video.sps);
  if (!avc || !sps) return fail(error, "track \"" + t.id + "\": unreadable parameter sets");
  track->codecs = mp4::codec_string(*avc, t.video.avc3);
  // Filler for input loss (C1.15c2): possible for this stream, or why not.
  track->filler = mp4::FillerFrames::make(t.video.sps, t.video.pps, &track->no_filler);
  if (t.frame_rate_milli) track->frame_ticks = uint64_t(t.video.timescale) * 1000 / t.frame_rate_milli;
  track->width = uint16_t(sps->width());
  track->height = uint16_t(sps->height());
  const Naming& n = config_.naming;
  track->init_path = n.prefix + expand(n.init, t.id, 0);
  track->playlist_path = n.prefix + expand(n.media_playlist, t.id, 0);
  tracks_.push_back(std::move(track));
  return true;
}

// Every file of the session must have a name of its own — with the real track
// ids, not only the sample one validate() tries ("master" as a track id would
// turn the media playlist into master.m3u8, over the multivariant playlist).
bool IngestSession::check_names(std::string* error) const {
  const Naming& n = config_.naming;
  std::vector<std::pair<std::string, std::string>> files;  // path, what it is
  if (config_.interface == Interface::dash || (config_.interface == Interface::cmaf && config_.cmaf_mpd))
    files.push_back({n.prefix + n.mpd, "the MPD"});
  if (config_.interface == Interface::hls) files.push_back({n.prefix + n.multivariant, "the multivariant playlist"});
  for (const auto& t : tracks_) {
    files.push_back({t->init_path, "the CMAF header of \"" + t->config.id + "\""});
    if (config_.interface == Interface::hls) files.push_back({t->playlist_path, "the playlist of \"" + t->config.id + "\""});
  }
  for (size_t i = 0; i < files.size(); i++)
    for (size_t j = i + 1; j < files.size(); j++)
      if (files[i].first == files[j].first)
        return *error = files[i].second + " and " + files[j].second + " would both be \"" + files[i].first + "\"", false;
  std::vector<MediaPattern> patterns;
  for (const auto& t : tracks_) patterns.push_back(media_pattern(n.prefix + n.media, t->config.id));
  for (size_t k = 0; k < patterns.size(); k++) {
    for (const auto& f : files)
      if (patterns[k].matches(f.first))
        return *error = f.second + " \"" + f.first + "\" looks like a segment of \"" + tracks_[k]->config.id + "\"", false;
    for (size_t j = k + 1; j < patterns.size(); j++)
      if (patterns_overlap(patterns[k], patterns[j]))
        return *error = "segments of \"" + tracks_[k]->config.id + "\" and \"" + tracks_[j]->config.id + "\" can get the same name",
               false;
  }
  return true;
}

bool IngestSession::send(Upload&& u) {
  std::string why;
  if (!sink_.upload(std::move(u), &why)) {
    failed_ = true;
    error_ = "upload failed: " + why;
    return false;
  }
  uploads_++;
  return true;
}

bool IngestSession::send(std::string path, Bytes body) {
  Upload u;
  u.method = config_.method;
  u.content_type = content_type_for(path);
  u.path = std::move(path);
  u.body = std::move(body);
  return send(std::move(u));
}

bool IngestSession::send_multivariant() {
  std::vector<hls::VariantStream> variants;
  const std::string path = config_.naming.prefix + config_.naming.multivariant;
  for (const auto& t : tracks_) {
    hls::VariantStream v;
    v.uri = relative_path(path, t->playlist_path);
    v.bandwidth = t->config.bandwidth;
    v.codecs = t->codecs;
    v.width = t->width;
    v.height = t->height;
    v.frame_rate_milli = t->config.frame_rate_milli;
    variants.push_back(v);
  }
  std::string text, why;
  if (!hls::write_multivariant_playlist(variants, text, &why)) return failed_ = true, error_ = why, false;
  multivariant_sent_ = true;
  return send(path, Bytes(text.begin(), text.end()));
}

bool IngestSession::send_playlist(Track& t, bool final) {
  std::string text = final ? t.playlist->final() : t.playlist->segments() ? t.playlist->growing() : t.playlist->initial();
  if (!send(t.playlist_path, Bytes(text.begin(), text.end()))) return false;
  t.playlist_sent = true;
  if (final) t.final_sent = true;
  return true;
}

// The DASH description of the (one) track, in one of three forms:
//   live_nominal  dynamic, one nominal segment duration: players compute from the
//                 wall clock which segment exists — valid while segments stay on the grid
//   live          dynamic, a timeline of the segments so far: players refetch it
//   final         static, a timeline of every segment
bool IngestSession::send_mpd(bool live_nominal, bool final) {
  std::string text, why;
  // C1.25c: a nominal duration if asked and the segments allow it; else the timeline.
  const bool final_nominal = final && config_.mpd_final_nominal &&
                             mpd_->write(dash::MpdType::static_presentation, dash::SegmentTiming::nominal_duration, now_utc_ms_, text, &why);
  // A nominal duration was asked for but the segments do not lie on their grid: say so.
  if (final && config_.mpd_final_nominal && !final_nominal) problem("the last MPD has a timeline, not one duration: " + why);
  bool ok = final_nominal  ? true
            : final        ? mpd_->write(dash::MpdType::static_presentation, dash::SegmentTiming::timeline, now_utc_ms_, text, &why)
            : live_nominal ? mpd_->write(dash::MpdType::dynamic_presentation, dash::SegmentTiming::nominal_duration, now_utc_ms_, text, &why)
                           : mpd_->write(dash::MpdType::dynamic_presentation, dash::SegmentTiming::timeline, now_utc_ms_, text, &why);
  if (!ok) return failed_ = true, error_ = "MPD: " + why, false;
  if (live_nominal) nominal_mpd_out_ = true;
  return send(config_.naming.prefix + config_.naming.mpd, Bytes(text.begin(), text.end()));
}

// On an epoch timeline a decode time IS a wall-clock time: one that is far from
// the clock is a timeline that is not one (decode times from a camera's own
// clock, counted from its boot).
bool IngestSession::epoch_check(uint64_t first_decode_time, int64_t utc_ms, uint32_t timescale, std::string* error) const {
  const int64_t media_s = int64_t(first_decode_time / timescale), clock_s = utc_ms / 1000;
  if (media_s - clock_s > 3600 || clock_s - media_s > 3600)
    return *error = "epoch timeline: the first decode time is " + std::to_string(media_s) + " s since 1970, the clock says " +
                    std::to_string(clock_s) + " s — decode times must count from 1970",
           false;
  return true;
}

bool IngestSession::start(uint64_t first_decode_time, int64_t utc_ms, std::string* error) {
  if (failed_) return fail(error, "the session failed earlier: " + error_);
  if (started_) return fail(error, "start() twice");
  if (!validate(config_, error)) return false;
  if (tracks_.empty()) return fail(error, "no track");
  if (utc_ms <= 0) return fail(error, "no wall-clock time: a live manifest needs one");
  const bool mpd = config_.interface == Interface::dash || (config_.interface == Interface::cmaf && config_.cmaf_mpd);
  const bool hls = config_.interface == Interface::hls;
  const bool at_start = config_.manifest_updates == ManifestUpdates::start_and_end;
  if (mpd && tracks_.size() != 1)
    return fail(error, "an MPD with several tracks is not written yet (one Representation per MpdWriter)");
  if (mpd || hls)
    for (const auto& t : tracks_)
      if (t->config.bandwidth == 0) return fail(error, "track \"" + t->config.id + "\": a manifest needs its bandwidth");
  const uint32_t timescale = tracks_[0]->config.video.timescale;
  mp4::SegmenterConfig sc = config_.segments;
  sc.timescale = timescale;  // the segment settings, checked against the tracks' real clock
  // C1.15c: what DASH-IF asks the segments to carry.
  const bool epoch = config_.epoch_timeline;
  std::string why;
  if (epoch && !epoch_check(first_decode_time, utc_ms, timescale, &why)) return fail(error, why);
  if (epoch) {
    sc.grid_origin = 0;     // K × SegmentDuration since 1970
    sc.first_segment = 0;   // segment K is numbered K
  }
  if (config_.producer_times) {
    // One pair of times for the whole recording: media time 0 IS 1970 on an epoch timeline.
    sc.prft = epoch ? mp4::SegmenterConfig::WallClock{0, 0} : mp4::SegmenterConfig::WallClock{first_decode_time, utc_ms * 1000};
  }
  sc.chunk_styp = config_.mark_chunks && sc.styp;
  // Streaming: the first styp has left when finish() comes, so lmsg goes in-band (C1.18b).
  sc.last_brand_in_band = streaming() && config_.mark_last;
  if (!mp4::Segmenter::validate(sc, error)) return false;
  if (!check_names(error)) return false;
  segment_config_ = sc;
  // The number of the first segment, for the manifests (on an epoch timeline: its slot).
  const uint64_t first_number = mp4::Segmenter::first_number(sc, first_decode_time);
  started_ = true;
  now_utc_ms_ = utc_ms;
  first_decode_time_ = first_decode_time;
  const Naming& n = config_.naming;

  for (auto& t : tracks_) {
    if (hls) {
      hls::MediaPlaylistConfig pc;
      pc.init_uri = relative_path(t->playlist_path, t->init_path);
      pc.timescale = timescale;
      pc.target_duration = uint32_t(ceil_div(config_.segments.segment_ms, 1000));
      pc.media_sequence = first_number;
      pc.type = config_.playlist_type;
      pc.final_type = config_.final_playlist_type;
      t->playlist.emplace(pc);
    }
    sc.track_id = t->config.video.track_id;
    t->collector = std::make_unique<Collector>(*this, *t, streaming());
    t->segmenter = std::make_unique<mp4::Segmenter>(sc, *t->collector);
  }
  if (mpd) {
    const Track& t = *tracks_[0];
    const std::string mpd_path = n.prefix + n.mpd;
    dash::MpdConfig mc;
    mc.representation_id = t.config.id;
    mc.codecs = t.codecs;
    mc.bandwidth = t.config.bandwidth;
    mc.width = t.width;
    mc.height = t.height;
    mc.frame_rate_milli = t.config.frame_rate_milli;
    // The templates as seen from the MPD; $Number$ stays for the player, $RepresentationID$ too
    // unless the receiver wants the track's id written in (C1.25c).
    const std::string init = config_.mpd_names_expanded ? expand_id(n.init, t.config.id) : n.init;
    const std::string media = config_.mpd_names_expanded ? expand_id(n.media, t.config.id) : n.media;
    mc.initialization = relative_path(mpd_path, n.prefix + init);
    mc.media = relative_path(mpd_path, n.prefix + media);
    mc.timescale = timescale;
    mc.mime_type_on_representation = config_.mpd_mime_on_representation;
    // A nominal last MPD only when exact to a frame and a half (capture-time jitter, an encoder a
    // frame late); 1/20 of a segment when the frame rate is unknown. Never 0 (that means DASH's half).
    if (config_.mpd_final_nominal)
      mc.nominal_max_offset = std::max<uint64_t>(
          1, t.config.frame_rate_milli ? uint64_t(timescale) * 1500 / t.config.frame_rate_milli
                                       : uint64_t(config_.segments.segment_ms) * timescale / 20000);
    mc.start_number = first_number;
    mc.presentation_time_offset = first_decode_time;  // a static MPD starts at the first segment
    mc.epoch_timeline = epoch;                         // a live one at 1970, if the times count from there
    mc.nominal_duration = uint64_t(config_.segments.segment_ms) * timescale / 1000;
    // Segment k counts as available at availabilityStartTime + k × duration. Segments end
    // at keyframes, a little after their grid point, so the anchor is one segment after
    // the start: no player asks for a segment that is not there yet.
    mc.availability_start_ms = utc_ms + config_.segments.segment_ms;
    mc.minimum_update_period_ms = config_.segments.segment_ms;  // players refetch, and see the end
    // The true time, for a player whose clock differs: the Date header of the receiver's
    // answer to a HEAD request for the MPD itself.
    mc.utc_timing_scheme = "urn:mpeg:dash:utc:http-head:2014";
    mc.utc_timing_value = relative_path(mpd_path, mpd_path);
    mpd_ = std::make_unique<dash::MpdWriter>(mc);
  }

  // Manifests that come first: the Interface-1 MPD (it tells the receiver the
  // names), and in start_and_end mode the opening manifests of Interface-2.
  if (mpd && (config_.interface == Interface::cmaf || at_start) && !send_mpd(true, false))
    return fail(error, error_);
  if (hls && at_start) {
    if (!send_multivariant()) return fail(error, error_);
    for (auto& t : tracks_)
      if (!send_playlist(*t, false)) return fail(error, error_);
  }
  // The CMAF headers.
  for (auto& t : tracks_)
    if (!send(t->init_path, t->init)) return fail(error, error_);
  return true;
}

bool IngestSession::push(size_t track, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe,
                         int64_t utc_ms, std::string* error, bool contiguous) {
  if (failed_) return fail(error, "the session failed earlier: " + error_);
  if (!started_ || finished_) return fail(error, started_ ? "push() after finish()" : "push() before start()");
  if (track >= tracks_.size()) return fail(error, "no track " + std::to_string(track));
  now_utc_ms_ = utc_ms;
  Track& t = *tracks_[track];
  // A jump in time: the camera was silent. Fill the gap first (C1.15c2).
  if (config_.fill_gaps && !contiguous && t.have_last && t.frame_ticks && decode_time > t.last_time + 2 * t.frame_ticks) {
    if (t.filler) {
      if (!fill(track, decode_time, utc_ms, error)) return false;
    } else {
      problem("track \"" + t.config.id + "\": a gap in the frames, and no filler: " + t.no_filler);
    }
  }
  if (t.awaiting_keyframe) {
    // Frames before the next keyframe refer to pictures the decoder no longer holds: they are
    // dropped, and filler takes their place — the track keeps its frame rate.
    if (t.filler && !fill(track, keyframe ? decode_time : decode_time + 1, utc_ms, error)) return false;
    if (!keyframe) {
      problem("track \"" + t.config.id + "\": frames after filler are dropped until the next keyframe");
      return true;
    }
    t.awaiting_keyframe = false;
    t.segmenter->cut();  // real pictures again: a segment of their own
  }
  if (t.config.video.avc3 && keyframe) {
    // avc3: a keyframe carries SPS and PPS — the encoder's own, or else the track's.
    if (!mp4::prepend_parameter_sets(t.config.video.sps, t.config.video.pps, sample, size, keyframe_))
      return fail(error, "track \"" + t.config.id + "\": a keyframe whose NAL lengths do not fill it");
    sample = keyframe_.data();
    size = keyframe_.size();
  }
  // The filler continues the numbering of the real frames: it reads each one's slice header.
  if (t.filler) t.filler->saw(sample, size);
  if (t.have_last && !t.config.frame_rate_milli && decode_time > t.last_time) t.frame_ticks = decode_time - t.last_time;
  return push_frame(t, sample, size, decode_time, keyframe, true) || fail(error, error_);
}

bool IngestSession::push_frame(Track& t, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, bool real) {
  std::string why;
  if (!t.segmenter->push(sample, size, decode_time, keyframe, &why)) {
    failed_ = true;
    error_ = "track \"" + t.config.id + "\": " + why;
  }
  if (failed_) return false;
  if (real) t.segment_real = true;
  t.have_last = true;
  t.last_time = decode_time;
  return true;
}

bool IngestSession::fill(size_t track, uint64_t until, int64_t utc_ms, std::string* error) {
  if (failed_) return fail(error, "the session failed earlier: " + error_);
  if (!started_ || finished_) return fail(error, started_ ? "fill() after finish()" : "fill() before start()");
  if (track >= tracks_.size()) return fail(error, "no track " + std::to_string(track));
  Track& t = *tracks_[track];
  if (!t.filler) return fail(error, "track \"" + t.config.id + "\": " + t.no_filler);
  if (!t.frame_ticks) return fail(error, "track \"" + t.config.id + "\": filler needs the frame rate (TrackConfig::frame_rate_milli)");
  now_utc_ms_ = utc_ms;
  uint64_t next = t.have_last ? t.last_time + t.frame_ticks : first_decode_time_;
  Bytes sample;
  std::string why;
  for (; next < until; next += t.frame_ticks) {
    // On the first frame at or after a grid point (or when nothing was recorded yet), filler
    // starts a segment: a grey IDR. Elsewhere the last picture again.
    const bool key = !t.have_last || next >= t.segmenter->next_boundary();
    if (key) {
      t.filler->grey(sample);
    } else if (!t.filler->repeat(sample, &why)) {
      // The stream's pictures cannot be repeated (a slice the filler cannot read: CABAC, or not
      // H.264 it knows). A gap is a defect in the timeline; failing the recording is worse: the
      // gap stays, it is reported, and this track gets no filler from now on (C1.20b).
      problem("track \"" + t.config.id + "\": a gap left unfilled: " + why);
      t.no_filler = why;
      t.filler.reset();
      return true;
    }
    if (!push_frame(t, sample.data(), sample.size(), next, key, false)) return fail(error, error_);
    // A segment that filler starts stays filler (real frames always start their own): when
    // streaming, its slat must be known now — the styp leaves with the first chunk.
    if (key && streaming() && config_.mark_filler && config_.segments.styp) t.segmenter->add_brand("slat");
    t.awaiting_keyframe = true;
  }
  return true;
}

// A segment is complete (called by the segmenter, inside push() or finish()).
void IngestSession::segment_complete(Track& t, const mp4::SegmentInfo& info, Bytes&& bytes, bool streamed) {
  if (failed_) return;
  const Naming& n = config_.naming;
  const uint32_t timescale = t.config.video.timescale;
  std::string path = n.prefix + expand(n.media, t.config.id, info.number);
  // Remembered for replace_lost(): the last 32 segments are plenty (the resend window holds ~3).
  size_t index = 0;
  while (tracks_[index].get() != &t) index++;
  recent_[path] = Recent{index, info};
  recent_order_.push_back(path);
  if (recent_order_.size() > 32) {
    recent_.erase(recent_order_.front());
    recent_order_.pop_front();
  }
  const bool replace_now = streamed && t.replace_when_complete && t.current_path == path;
  t.current_path.clear();
  t.replace_when_complete = false;
  if (streamed) {  // its body has gone already: end the request
    std::string why;
    const uint64_t id = t.upload_id;
    t.upload_id = 0;
    if (!id || !sink_.streaming()->end(id, &why)) {
      failed_ = true;
      if (error_.empty()) error_ = "upload failed: " + why;
      return;
    }
    uploads_++;
  } else if (!send_segment(t, info, std::move(bytes), timescale)) {
    return;
  }
  if (replace_now) {  // lost while it was being made: its substitute now that its span is known
    std::string why;
    if (!replace_lost(path, &why)) problem("track \"" + t.config.id + "\": " + path + " not replaced: " + why);
  }
  manifests_after_segment(t, info, path, timescale);
}

bool IngestSession::send_segment(Track& t, const mp4::SegmentInfo& info, Bytes&& bytes, uint32_t timescale) {
  const Naming& n = config_.naming;
  Upload u;
  u.method = config_.method;
  u.path = n.prefix + expand(n.media, t.config.id, info.number);
  u.content_type = content_type_for(u.path);
  u.body = std::move(bytes);
  // Brands added now that the segment is complete; its styp left the segmenter before
  // anyone knew (the whole segment is still here, and the styp may grow).
  //   lmsg: the track's last segment — "no more segments" (DASH-IF §6.2).
  //   slat: a segment of filler only (C1.15c2) — a receiver may replace it later.
  mp4::SegmentInfo sent = info;
  auto brand = [&](bool wanted, const char (&name)[5]) {
    if (!wanted || !config_.segments.styp) return true;
    std::string why;
    if (!mp4::add_segment_brand(u.body, name, &why)) {
      failed_ = true;
      error_ = "track \"" + t.config.id + "\": " + why;
      return false;
    }
    sent.bytes = u.body.size();
    return true;
  };
  if (!brand(info.last && config_.mark_last, "lmsg") || !brand(!t.segment_real && config_.mark_filler, "slat")) return false;
  if (config_.on_segment) config_.on_segment(SegmentUpload{t.config.id, timescale, sent}, u);
  return send(std::move(u));
}

namespace {
// Collects the one segment a substitute's own segmenter makes.
struct OneSegment : mp4::SegmentSink {
  Bytes bytes;
  mp4::SegmentInfo info;
  bool done = false;
  void on_segment_start(uint64_t, uint64_t) override {}
  void on_bytes(const uint8_t* d, size_t n) override { bytes.insert(bytes.end(), d, d + n); }
  void on_segment_end(const mp4::SegmentInfo& i) override {
    info = i;
    done = true;
  }
};
}  // namespace

bool IngestSession::replace_lost(const std::string& path, std::string* error) {
  auto bad = [&](const std::string& why) {
    if (error) *error = why;
    return false;
  };
  if (aborted_) return bad("the session was aborted: nothing more is sent");
  auto it = recent_.find(path);
  if (it == recent_.end()) {
    for (auto& t : tracks_)
      if (!t->current_path.empty() && t->current_path == path) {  // still being made: when it is complete
        t->replace_when_complete = true;
        return true;
      }
    return bad(path + ": not a recent segment of this session");
  }
  Track& t = *tracks_[it->second.track];
  const mp4::SegmentInfo info = it->second.info;
  std::string why;
  auto filler = mp4::FillerFrames::make(t.config.video.sps, t.config.video.pps, &why);
  if (!filler) return bad("no filler for track \"" + t.config.id + "\": " + why);
  const uint64_t frame = t.frame_ticks ? t.frame_ticks : 3000;
  // Its own segmenter: one segment, the lost one's number, starting at the lost one's start.
  mp4::SegmenterConfig sc = segment_config_;
  sc.track_id = t.config.video.track_id;
  sc.first_segment = info.number;
  sc.grid_origin = info.start;
  sc.chunk_ms = 0;
  sc.last_brand_in_band = false;
  OneSegment out;
  mp4::Segmenter seg(sc, out);
  Bytes sample;
  filler->grey(sample);  // a segment starts with a keyframe: a grey one
  filler->saw(sample.data(), sample.size());
  if (!seg.push(sample.data(), sample.size(), info.start, true, &why)) return bad(why);
  for (uint64_t at = info.start + frame; at < info.start + info.duration; at += frame) {
    if (!filler->repeat(sample, &why)) return bad(why);
    if (!seg.push(sample.data(), sample.size(), at, false, &why)) return bad(why);
  }
  if (!seg.finish(info.start + info.duration, &why) || !out.done) return bad("the substitute was not made: " + why);
  // The segment as it was announced: its number and span — and slat (and lmsg if it was the last).
  mp4::SegmentInfo made = out.info;
  made.number = info.number;
  made.last = info.last;
  Upload u;
  u.method = config_.method;
  u.path = path;
  u.content_type = content_type_for(path);
  u.body = std::move(out.bytes);
  u.keep = true;  // small, and the repair itself: the budget must not drop it
  if (config_.segments.styp) {
    if (!mp4::add_segment_brand(u.body, "slat", &why)) return bad(why);
    if (info.last && config_.mark_last && !mp4::add_segment_brand(u.body, "lmsg", &why)) return bad(why);
  }
  made.bytes = u.body.size();
  if (config_.on_segment) config_.on_segment(SegmentUpload{t.config.id, t.config.video.timescale, made}, u);
  // Kept in recent_: if the substitute is lost too, it can be made again.
  std::string sink_error;
  if (!sink_.upload(std::move(u), &sink_error)) return bad(sink_error);
  uploads_++;
  return true;
}

// After a segment has gone: the manifests that name it, where the interface asks for them.
void IngestSession::manifests_after_segment(Track& t, const mp4::SegmentInfo& info, const std::string& path, uint32_t timescale) {
  const bool every = config_.manifest_updates == ManifestUpdates::every_segment;
  if (mpd_) {
    if (mpd_->add_segment(info.start, info.duration) && !t.playlist) t.listed.push_back(info.number);
    if (nominal_mpd_out_ && !drift_reported_ && t.segmenter->off_grid()) {
      drift_reported_ = true;
      problem("segment " + std::to_string(info.number) + " starts in grid slot " + std::to_string(info.slot) +
              ": the live MPD already sent (one nominal segment duration) no longer matches the segments — "
              "a keyframe came late or the keyframe interval does not divide SegmentDuration");
    }
    // Interface-2 DASH, every segment: the live MPD with the segments so far
    // (the last one comes complete, from finish()).
    if (config_.interface == Interface::dash && every && !t.finishing && !send_mpd(false, false)) return;
  }
  if (t.playlist) {
    if (t.playlist->add_segment(relative_path(t.playlist_path, path), info.duration)) t.listed.push_back(info.number);
    if (t.playlist->target_exceeded() && t.playlist_sent && !t.target_reported) {
      t.target_reported = true;
      problem("track \"" + t.config.id + "\": segment " + std::to_string(info.number) + " lasts " +
              hls::format_duration(info.duration, timescale) +
              " s, longer than the target duration the playlist already sent states — RFC 8216 §4.3.3.1 does not "
              "let it change; the keyframe interval must divide SegmentDuration");
    }
    if (every) {
      // DASH-IF §7.3.4: segment, then playlist. After the last segment, the final one.
      if (!send_playlist(t, t.finishing)) return;
      // The multivariant playlist names every media playlist: it follows the
      // first playlist of the last track to have one.
      bool all = true;
      for (const auto& other : tracks_) all = all && other->playlist_sent;
      if (all && !multivariant_sent_ && !send_multivariant()) return;
    }
  }
}

bool IngestSession::finish(uint64_t end_time, int64_t utc_ms, std::string* error) {
  if (failed_) return fail(error, "the session failed earlier: " + error_);
  if (!started_ || finished_) return fail(error, started_ ? "finish() twice" : "finish() before start()");
  finished_ = true;
  now_utc_ms_ = utc_ms;
  for (auto& t : tracks_) {
    t->finishing = true;
    std::string why;
    if (!t->segmenter->finish(end_time, &why)) {
      failed_ = true;
      error_ = "track \"" + t->config.id + "\": " + why;
    }
    if (failed_) return fail(error, error_);
  }
  // Closing manifests.
  if (config_.interface == Interface::hls) {
    if (!multivariant_sent_ && !send_multivariant()) return fail(error, error_);
    for (auto& t : tracks_)
      if (!t->final_sent && !send_playlist(*t, true)) return fail(error, error_);
  }
  if (config_.interface == Interface::dash && !send_mpd(false, true)) return fail(error, error_);
  return true;
}

bool IngestSession::abort(const std::function<bool(const std::string& path)>& arrived, int64_t utc_ms, size_t* kept,
                          std::string* error) {
  if (kept) *kept = 0;
  if (failed_) return fail(error, "the session failed earlier: " + error_);
  if (!started_ || finished_) return fail(error, started_ ? "abort() after finish()" : "abort() before start()");
  finished_ = true;
  aborted_ = true;
  now_utc_ms_ = utc_ms;
  const Naming& n = config_.naming;
  bool all = true;
  for (auto& t : tracks_) {
    t->upload_id = 0;  // the segment being made: its request was cancelled with the rest
    t->current_path.clear();
    t->replace_when_complete = false;
    // The unbroken run from the first segment, behind a header that arrived.
    size_t k = 0;
    if (arrived(t->init_path))
      while (k < t->listed.size() && arrived(n.prefix + expand(n.media, t->config.id, t->listed[k]))) k++;
    if (&t == &tracks_.front() && kept) *kept = k;
    if (k == 0) all = false;
    if (config_.interface == Interface::hls && k > 0) {  // a playlist that ends (ENDLIST) after them
      t->playlist->keep_first(k);
      if (!send_playlist(*t, true)) return fail(error, error_);
    }
    if (config_.interface == Interface::dash && mpd_ && k > 0) {  // one track: a static MPD of them
      mpd_->keep_first(k);
      if (!send_mpd(false, true)) return fail(error, error_);
    }
  }
  if (config_.interface == Interface::hls && all && !multivariant_sent_ && !send_multivariant()) return fail(error, error_);
  return true;
}

}  // namespace wr::ingest
