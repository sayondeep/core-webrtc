// receiver.cpp — Step C1.18c: a DASH-IF receiving entity's checks. See receiver.h.

#include "ingest/receiver.h"

#include "dash/mpd.h"
#include "hls/playlist.h"
#include "ingest/ingest.h"
#include "mp4/box.h"
#include "mp4/cmaf.h"
#include "mp4/sample_table.h"

namespace wr::ingest {

namespace {

Verdict answer(int status, const std::string& reason) {
  Verdict v;
  v.status = status;
  v.reason = reason;
  return v;
}

bool media_type(const std::string& type) {
  return type == "video/mp4" || type == "audio/mp4" || type == "application/mp4" || type == "video/iso.segment" ||
         type == "audio/iso.segment" || type == "text/mp4";
}

}  // namespace

Verdict Receiver::handle(const std::string& method, const std::string& path, const std::string& content_type, const Bytes& body) {
  if (method != "PUT" && method != "POST" && method != "DELETE") return answer(400, "method " + method + " is not an upload");
  // The path: safe, and under one of our publishing points.
  if (path.empty() || path[0] != '/' || path.find('?') != std::string::npos || path.find('#') != std::string::npos)
    return answer(403, "not a plain path");
  for (size_t start = 1; start <= path.size();) {
    const size_t end = std::min(path.find('/', start), path.size());
    const std::string part = path.substr(start, end - start);
    if (part == ".." || part == "." || (part.empty() && end != path.size())) return answer(403, "a path part \"" + part + "\" is not allowed");
    start = end + 1;
  }
  if (!config_.publishing_points.empty()) {
    bool ours = false;
    for (const std::string& p : config_.publishing_points) ours = ours || (path.size() > p.size() && path.compare(0, p.size(), p) == 0);
    if (!ours) return answer(404, "no publishing point here");
  }
  const std::string stored = path.substr(1);

  if (method == "DELETE") {  // §7.1.1: Interface-2 cleans up objects it no longer lists
    Verdict v = answer(200, "removed");
    v.action = Verdict::Action::remove;
    v.path = stored;
    stored_.erase(stored);
    return v;
  }
  // Table 6: the extension says the type, and the request must say the same.
  const std::string expected = content_type_for(stored);
  if (expected.empty()) return answer(415, "an extension DASH-IF Table 6 does not list");
  if (content_type.empty()) return answer(415, "no content type");
  if (content_type != expected) return answer(415, "content type " + content_type + ", but " + expected + " for this extension");

  Verdict v;
  if (expected == "application/dash+xml") {
    std::string why;
    if (!dash::parse_mpd(std::string(body.begin(), body.end()), &why)) return answer(400, "not a readable MPD: " + why);
    v = answer(200, "an MPD");
  } else if (expected == "application/vnd.apple.mpegurl") {
    const std::string text(body.begin(), body.end());
    std::string why;
    const bool ok = hls::is_master(text) ? hls::parse_master(text, &why).has_value() : hls::parse_media(text, &why).has_value();
    if (!ok) return answer(400, "not a readable playlist: " + why);
    v = answer(200, "a playlist");
  } else if (media_type(expected)) {
    const size_t slash = stored.rfind('/');
    v = media(stored, slash == std::string::npos ? "" : stored.substr(0, slash), body);
    if (v.status >= 300) return v;
  } else {
    v = answer(200, "stored");
  }
  v.action = Verdict::Action::store;
  v.path = stored;
  v.status = stored_.insert(stored).second ? 201 : 200;
  return v;
}

Verdict Receiver::media(const std::string& path, const std::string& track_key, const Bytes& body) {
  // Header or segment? The first box says.
  uint32_t first = 0;
  bool moov = false;
  mp4::walk(body.data(), body.size(), [&](const mp4::Box& b) {
    if (b.depth != 0) return;
    if (!first) first = b.type;
    moov = moov || b.type == mp4::fourcc("moov");
  });
  std::string error;
  if (first == mp4::fourcc("ftyp") && moov) {  // a CMAF header
    auto report = mp4::check_cmaf(body.data(), body.size(), &error);
    if (!report) return answer(400, "not readable as MP4: " + error);
    for (const auto& f : report->findings)
      if (f.verdict == mp4::Verdict::fail) return answer(400, std::string("CMAF header: ") + f.id + ": " + f.detail);
    Track& t = tracks_[track_key];
    t.header = body;
    t.have_next = false;  // a new header (a restart): the timeline starts again
    return answer(200, "a CMAF header");
  }
  if (first != mp4::fourcc("styp") && first != mp4::fourcc("moof") && first != mp4::fourcc("prft") &&
      first != mp4::fourcc("sidx"))  // C1.25c: an indexed segment without a styp starts with its index
    return answer(400, "neither a CMAF header nor a segment");
  auto it = tracks_.find(track_key);
  if (it == tracks_.end()) return answer(412, "a segment before its track's CMAF header");
  Track& t = it->second;
  // The CMAF checks on header + segment: the segment as part of its track.
  Bytes whole = t.header;
  whole.insert(whole.end(), body.begin(), body.end());
  auto report = mp4::check_cmaf(whole.data(), whole.size(), &error);
  if (!report) return answer(400, "not readable as CMAF: " + error);
  for (const auto& f : report->findings)
    if (f.verdict == mp4::Verdict::fail) return answer(400, std::string("segment: ") + f.id + ": " + f.detail);
  auto tracks = mp4::read_tracks(whole.data(), whole.size(), &error);
  if (!tracks || tracks->empty() || (*tracks)[0].samples.empty()) return answer(400, "a segment without frames");
  const auto& samples = (*tracks)[0].samples;
  const uint64_t start = samples.front().decode_time;
  if (t.have_next && start != t.next_decode && start != t.last_start)
    problems_.push_back(path + ": starts at " + std::to_string(start) + ", the track's last segment ended at " +
                        std::to_string(t.next_decode) + (start > t.next_decode ? " (a gap)" : " (an overlap)"));
  t.last_start = start;
  t.next_decode = samples.back().decode_time + samples.back().duration;
  t.have_next = true;
  return answer(200, "a segment of " + std::to_string(samples.size()) + " frames");
}

}  // namespace wr::ingest
