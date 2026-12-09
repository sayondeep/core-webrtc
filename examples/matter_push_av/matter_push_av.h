// matter_push_av.h — Step C1.15e: Matter's Push AV Stream Transport as SETTINGS
// on the generic DASH-IF ingest library (src/ingest). Nothing here is in the
// library, and nothing of the library knows Matter.
//
// Spec: connectedhomeip-spec src/app_clusters/PushAVStreamTransport.adoc, "CMAF
// Ingestion" (S:line below). Matter builds on DASH-IF Live Media Ingest v1.2
// and changes four things:
//
//   names       session_<N>/<track>/segment_<1001..>.m4s     S:83-107
//               session_<N>/<track>/<track>.init             S:156, 174
//               session_<N>/index.mpd, session_<N>/index.m3u8,
//               session_<N>/<track>/index.m3u8              S:151, 169, 173
//   manifests   Interface-1: none.  DASH and HLS: only at the start (DASH: a
//               dynamic MPD; HLS: the multivariant playlist, then per track an
//               EVENT playlist without segments) and at the end (DASH: static
//               with a SegmentTimeline; HLS: every #EXTINF, ENDLIST last)
//                                                            S:148-188
//   a header    X-EXTINF-duration on every HLS segment: its #EXTINF duration,
//               so the server can extend the playlist itself  S:179
//   sessions    a recording is cut into SESSIONS. A continuous trigger: fixed
//               five minutes; every trigger activation starts a new one. Each
//               session repeats the init segments and manifests, and its
//               segments count from 1001 again. SessionNumber goes on
//               (persisted by the Node, 1 on first allocation)  S:85, 95, 119-127
//
// HTTP/2 with a TLS client certificate (S:36, 44) is the sender's business
// (C1.16-C1.19): this produces the requests, in order, for an UploadSink.
//
// Not yet: audio tracks (C1.28), and DASH with several tracks (an MPD with
// several Representations arrives with audio) — refused with a message.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ingest/ingest.h"

namespace matter_push_av {

// CMAFInterfaceEnum (S:644-666).
enum class CmafInterface : uint8_t { interface1 = 0, interface2_dash = 1, interface2_hls = 2 };

// What a recorder uses of CMAFContainerOptionsStruct (S:744-774).
struct ContainerOptions {
  CmafInterface interface = CmafInterface::interface1;
  uint16_t segment_duration_ms = 4000;  // 500-65500, a multiple of the keyframe interval; 4000 recommended
  uint16_t chunk_duration_ms = 0;       // 0 = no chunks; at most SegmentDuration / 2
};

// One video stream of the transport (VideoStreams, S:131-137).
struct VideoStream {
  std::string name = "video";  // VideoStreamName: the track name, 1-16 characters
  // Parameter sets, bandwidth, frame rate, keyframe interval. Its `id` is set from `name`.
  wr::ingest::TrackConfig track;
};

struct TransportConfig {
  ContainerOptions options;
  std::vector<VideoStream> video;
  uint64_t session_number = 1;      // the SessionNumber the next session gets (persisted; 1 at first allocation)
  uint32_t max_session_ms = 300000; // a session ends after five minutes (S:119-127); shorter for tests
  // C1.25a: false when the caller cuts the sessions itself — connectedhomeip's PushAVTransport
  // counts the five minutes and the session numbers (they are in its events), and begins a new
  // clip for each session. Then a clip is exactly one session.
  bool split_by_time = true;
  // The DASH-IF parts that are no Matter question: prft, lmsg, cmfl, slat, filler, avc3 (C1.15c).
  bool producer_times = true, mark_chunks = true, mark_last = true, mark_filler = true;
  // ONLY for Matter's reference server (connectedhomeip push_av_server) — a certification
  // and reference tool; production servers (e.g. SmartThings) may accept what it refuses.
  // Off (default): the Matter spec and DASH-IF. Set: every known adaptation to that server:
  //  - HLS playlists (C1.15f): its check is older than the spec — it refuses the initial
  //    media playlist with #EXT-X-PLAYLIST-TYPE:EVENT (S:173 requires it) and wants the
  //    final one to say VOD. Set: no type at first, VOD at the end.
  //  - resending (C1.20b): it refuses an init segment once a track's segments started and a
  //    segment number it has seen, so DASH-IF's "resend the CMAF header after any error" and
  //    "resend objects that got 400/403" turn one refusal into two. Set: neither (UploadRules).
  //    The spec's upload order (S:142) describes the normal flow; it says nothing about retries.
  bool reference_server = false;
  // C1.25c — segments and MPD as upstream's Linux camera uploads them (FFmpeg's DASH muxer with
  // +cmaf+dash, use_timeline=0), for receivers built against that camera:
  //  - a sidx in every (unchunked) segment, styp brand msix (SegmenterConfig::index);
  //  - mimeType also on the Representation (IngestConfig::mpd_mime_on_representation);
  //  - with upstream_nominal: the last DASH MPD with one nominal segment duration instead of
  //    S:158's SegmentTimeline (IngestConfig::mpd_final_nominal) — only when every segment starts
  //    within a frame of its nominal place; else the timeline.
  // SmartThings: without the sidx its server refuses segments ("duration could not be parsed");
  // the spec's MPD alone it cannot serve ("segment had no definition in the mpd"); all three
  // together it plays. Off: the spec and DASH-IF as written.
  bool upstream_style = false;
  bool upstream_nominal = true;
  // SegmenterConfig::early_keyframe_ms: with keyframes asked for at every segment boundary, about
  // a frame and a half (0: a twentieth of a segment).
  uint32_t early_keyframe_ms = 0;
};

constexpr uint32_t kFirstSegment = 1001;  // S:95: every track of every session starts here
constexpr uint32_t kLastSegment = 9999;   // S:95 (uint16, "will likely never exceed 9999")

// Matter's names and manifest rules for session `session_number`, as settings
// of the generic library. (The HLS header is added by Transport; see on_segment.)
wr::ingest::IngestConfig ingest_config(const ContainerOptions& options, uint64_t session_number);

// One Push AV transport: a sequence of sessions, each an IngestSession.
class Transport {
 public:
  Transport(TransportConfig config, wr::ingest::UploadSink& sink);
  ~Transport();

  // False (and why) for options Matter does not allow, or that this cannot do yet.
  static bool validate(const TransportConfig& config, std::string* error = nullptr);

  // The first session starts with the first frame (`first_decode_time`, its
  // capture time `utc_ms`). A Node needs UTC time first (S:1172: InvalidTime).
  bool start(uint64_t first_decode_time, int64_t utc_ms, std::string* error = nullptr);

  // One frame of video stream `stream`. When the session is five minutes old
  // (or new_session() was called) and this keyframe of the first stream begins
  // a new segment, the session ends here and the next begins with this frame.
  bool push(size_t stream, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, int64_t utc_ms,
            std::string* error = nullptr, bool contiguous = false);

  // The camera is silent: filler up to `until` (see IngestSession::fill).
  bool fill(size_t stream, uint64_t until, int64_t utc_ms, std::string* error = nullptr);

  // C1.23a: a lost segment of the current session replaced by filler (IngestSession::replace_lost).
  bool replace_lost(const std::string& path, std::string* error = nullptr) {
    if (!session_) {
      if (error) *error = "no session";
      return false;
    }
    return session_->replace_lost(path, error);
  }

  // A trigger activation (S:127): the next segment boundary starts a new session.
  void new_session() { new_session_ = true; }

  // The transport stops: the session's last segments and closing manifests.
  bool finish(uint64_t end_time, int64_t utc_ms, std::string* error = nullptr);

  // C1.23b: SetTransportStatus Inactive (S:1356-1361) — after the uploader removed what was queued
  // and cancelled what was in progress (RST_STREAM CANCEL): "any Container specific session closing
  // uploads", naming only the current session's segments that `arrived` (IngestSession::abort).
  // PushTransportEnd is the app's (on the recorder's clip_ended).
  bool abort(const std::function<bool(const std::string& path)>& arrived, int64_t utc_ms, size_t* kept = nullptr,
             std::string* error = nullptr);

  uint64_t session_number() const { return session_number_; }       // of the current session: persist it
  int64_t session_started_ms() const { return session_started_ms_; } // SessionStartedTimestamp
  uint64_t sessions() const { return sessions_; }                    // started so far
  // What went wrong without stopping, from every session ("session_N: ...").
  const std::vector<std::string>& problems() const { return problems_; }

 private:
  bool open_session(uint64_t first_decode_time, int64_t utc_ms, std::string* error);
  bool close_session(uint64_t end_time, int64_t utc_ms, std::string* error);

  TransportConfig config_;
  wr::ingest::UploadSink& sink_;
  std::unique_ptr<wr::ingest::IngestSession> session_;
  uint64_t session_number_ = 0;
  int64_t session_started_ms_ = 0;
  uint64_t sessions_ = 0;
  bool new_session_ = false;
  std::vector<std::string> problems_;
};

}  // namespace matter_push_av
