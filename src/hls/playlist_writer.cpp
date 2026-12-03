// playlist_writer.cpp — Step C1.11: HLS playlists as text. See playlist_writer.h.

#include "hls/playlist_writer.h"

namespace wr::hls {

namespace {

// A URI or attribute value must stay on its line and inside its quotes.
bool plain(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s)
    if (static_cast<unsigned char>(c) < 0x21 || c == '"' || c == 0x7f) return false;
  return true;
}

// `value` with exactly `digits` decimal places, from an integer scaled by 10^digits.
std::string fixed(uint64_t scaled, int digits) {
  uint64_t unit = 1;
  for (int i = 0; i < digits; i++) unit *= 10;
  std::string fraction = std::to_string(scaled % unit);
  return std::to_string(scaled / unit) + "." + std::string(size_t(digits) - fraction.size(), '0') + fraction;
}

}  // namespace

std::string format_duration(uint64_t ticks, uint32_t timescale) {
  if (timescale == 0) return "0.00000";
  // Whole seconds and the remainder apart, so ticks * 100000 cannot overflow.
  uint64_t whole = ticks / timescale, rest = ticks % timescale;
  uint64_t hundred_thousandths = (rest * 100000 + timescale / 2) / timescale;  // rounded to nearest
  return fixed(whole * 100000 + hundred_thousandths, 5);
}

bool MediaPlaylistWriter::add_segment(const std::string& uri, uint64_t duration_ticks) {
  if (!plain(uri) || uri[0] == '#' || duration_ticks == 0) return false;
  segments_.push_back({uri, duration_ticks});
  // What RFC 8216 compares with the target duration: the duration rounded to the nearest second.
  uint64_t rounded = (duration_ticks + config_.timescale / 2) / config_.timescale;
  if (rounded > longest_) longest_ = uint32_t(rounded);
  if (rounded > config_.target_duration) target_exceeded_ = true;
  return true;
}

std::string MediaPlaylistWriter::write(bool with_segments, bool ended, PlaylistType type) const {
  uint32_t target = config_.target_duration;
  if (with_segments && longest_ > target) target = longest_;

  std::string s = "#EXTM3U\n";
  s += "#EXT-X-VERSION:7\n";                                  // 7: fMP4 segments with EXT-X-MAP
  s += "#EXT-X-TARGETDURATION:" + std::to_string(target) + "\n";
  s += "#EXT-X-MEDIA-SEQUENCE:" + std::to_string(config_.media_sequence) + "\n";
  if (type == PlaylistType::event) s += "#EXT-X-PLAYLIST-TYPE:EVENT\n";  // only ever grows at the end
  if (type == PlaylistType::vod) s += "#EXT-X-PLAYLIST-TYPE:VOD\n";      // will never change
  s += "#EXT-X-INDEPENDENT-SEGMENTS\n";                       // every segment starts with a keyframe
  s += "#EXT-X-MAP:URI=\"" + config_.init_uri + "\"\n";       // the init segment
  if (with_segments)
    for (const Segment& seg : segments_) {
      s += "#EXTINF:" + format_duration(seg.ticks, config_.timescale) + ",\n";
      s += seg.uri + "\n";
    }
  if (ended) s += "#EXT-X-ENDLIST\n";
  return s;
}

std::string MediaPlaylistWriter::initial() const { return write(false, false, config_.type); }
std::string MediaPlaylistWriter::growing() const { return write(true, false, config_.type); }
std::string MediaPlaylistWriter::final() const { return write(true, true, config_.final_type); }

bool write_multivariant_playlist(const std::vector<VariantStream>& variants, std::string& out, std::string* error) {
  auto fail = [&](const std::string& text) {
    if (error) *error = text;
    return false;
  };
  if (variants.empty()) return fail("a multivariant playlist needs at least one stream");
  std::string s = "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-INDEPENDENT-SEGMENTS\n";
  for (const VariantStream& v : variants) {
    if (!plain(v.uri)) return fail("a stream needs a URI without spaces or quotes");
    if (v.bandwidth == 0) return fail("a stream needs BANDWIDTH: the encoder's bitrate");
    if (!plain(v.codecs)) return fail("a stream needs its codec string");
    s += "#EXT-X-STREAM-INF:BANDWIDTH=" + std::to_string(v.bandwidth) + ",CODECS=\"" + v.codecs + "\"";
    if (v.width && v.height) s += ",RESOLUTION=" + std::to_string(v.width) + "x" + std::to_string(v.height);
    if (v.frame_rate_milli) s += ",FRAME-RATE=" + fixed(v.frame_rate_milli, 3);
    s += "\n" + v.uri + "\n";
  }
  out = s;
  return true;
}

}  // namespace wr::hls
