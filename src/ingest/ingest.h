// ingest.h — Step C1.15b: what to upload, and in which order — DASH-IF Live Media Ingest.
//
// The recorder makes CMAF segments (C1.8–C1.10) and describes them as HLS
// playlists (C1.11) and DASH manifests (C1.12). A RECEIVER somewhere stores
// them and serves them to players. How the files travel there is a standard of
// its own: DASH-IF Live Media Ingest v1.2 (https://dashif.org/Ingest/), with
// two interfaces:
//
//   Interface-1  "CMAF ingest"   the media only: per track a CMAF header, then
//                                one CMAF segment per HTTP request; optionally an
//                                MPD first, which names the tracks (§6)
//   Interface-2  "DASH / HLS"    the media AND the manifests a player needs, so a
//                                plain web server can serve the result (§7)
//
// This file turns "a track started / a segment is complete / the recording
// ended" into the list of HTTP requests that standard prescribes, in order.
// It sends nothing itself (sending is HTTP/2, C1.16–C1.19): each request goes
// to an UploadSink — a file tree for tests, a network connection later.
//
// What goes out with the default settings (one track "video"):
//
//   Interface-1          Interface-2 HLS               Interface-2 DASH
//   manifest.mpd  (opt.) video/init.cmfv               video/init.cmfv
//   video/init.cmfv      video/segment-1.cmfv          video/segment-1.cmfv
//   video/segment-1.cmfv video.m3u8       1 segment    manifest.mpd   live, 1 segment
//   video/segment-2.cmfv master.m3u8      the tracks   video/segment-2.cmfv
//   ...                  video/segment-2.cmfv          manifest.mpd   live, 2 segments
//                        video.m3u8       2 segments   ...
//                        ...  the last one with ENDLIST manifest.mpd  static, every segment
//
// The order is DASH-IF §7.3.4 — "segment, then playlist" — taken one step
// further: a file goes out only after every file it names, so a receiver never
// holds a manifest that points at something it does not have. A manifest is
// uploaded again after every segment, describing exactly the segments that
// exist (ManifestUpdates::every_segment).
//
// Some protocols built on this standard upload their manifests only at the
// start (empty, or with one nominal segment duration) and at the end, and let
// the receiver follow the segments in between (ManifestUpdates::start_and_end).
// The opening manifests then name files that follow right after them.
//
// Generic: nothing here is Matter's. A protocol on top changes settings, not
// code — Matter's Push AV (examples/matter_push_av, C1.15e) sets its own names
// (session_N/<track>/segment_1001.m4s), uploads its manifests at the start and
// the end, and adds a header to each segment through `on_segment`.
//
// Names come from TEMPLATES, as in a DASH SegmentTemplate: $RepresentationID$
// is the track's id, $Number$ the segment number. DASH-IF §6.2.16 requires
// $RepresentationID$ in the CMAF header and segment names, so tracks never
// collide; the session also checks the real names of all tracks against each
// other. Every path is relative to the PUBLISHING POINT, the URL the receiver
// gave; manifests refer to files with paths relative to themselves, so the
// tree can be served from anywhere.
//
// Segment durations. Segments end at keyframes (C1.10), so they last
// SegmentDuration only if the encoder's keyframe interval divides it. State
// the interval (TrackConfig::keyframe_interval_ms) and the session refuses one
// that does not. A keyframe that never comes still makes a longer segment;
// what that breaks — a manifest already sent that promised shorter ones — is
// reported in problems().
//
// The receiver keeps what it got: DASH-IF §7.1.2 asks for names that are unique
// across sessions — for a second recording to the same publishing point, set a
// different `prefix` (a session folder, a start time).
//
// What the segments carry for the receiver (C1.15c, DASH-IF §6.2 and §6.3):
//
//   prft before every moof      when each frame was captured (SHALL)
//   styp cmfl before a chunk    "a chunk, not a fragment" (SHOULD)
//   styp lmsg on the last one   "no more segments in this track" (SHOULD)
//   btrt in the CMAF header     the track's target bitrates (SHOULD)
//   avc3 (option)               parameter sets in the stream (SHOULD; Apple's HLS
//                               rules prefer avc1, so avc1 stays the default)
//   epoch timeline (option)     media time 0 = 1970: segment N covers
//                               N × SegmentDuration for every encoder (§6.9)
//   filler + styp slat          when frames stop, the track goes on (SHALL): the
//                               last picture frozen to the end of its segment,
//                               then segments of a grey IDR and repeats, each
//                               marked slat (C1.15c2, see fill())

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <map>
#include <deque>
#include <utility>
#include <vector>

#include "core/bytes.h"
#include "hls/playlist_writer.h"
#include "mp4/init_segment.h"
#include "mp4/segmenter.h"

namespace wr::dash {
class MpdWriter;
}

namespace wr::ingest {

enum class Interface {
  cmaf,  // Interface-1: CMAF ingest
  dash,  // Interface-2, DASH
  hls,   // Interface-2, HLS
};

enum class Method { put, post };  // DASH-IF §5.2: either; a receiver accepts both

// One HTTP request.
struct Upload {
  Method method = Method::put;
  std::string path;          // relative to the publishing point: "video/segment-1.cmfv"
  std::string content_type;  // DASH-IF Table 6, from the path's extension
  std::vector<std::pair<std::string, std::string>> headers;  // extra headers, in order
  Bytes body;
  // C1.23a: the sink must not let a resend budget drop it — a small filler substitute that
  // repairs a loss (IngestSession::replace_lost). Still resent after errors like the rest.
  bool keep = false;
};

class StreamingUploadSink;

// C1.20b. A protocol's rules for resending (what the uploader may send again). DASH-IF §5.3:
// "resend the CMAF header after any error response" and "resend objects that got 400 or 403".
// A protocol that fixes the upload order (Matter) says no to both: its receiver refuses an init
// segment after segments started, and a segment number it has already judged. Resending what a
// lost connection or a 5xx cut short is always allowed — the receiver never accepted it.
struct UploadRules {
  bool resend_header_after_error = true;
  bool resend_after_400_403 = true;
};

// Where the requests go. False: the request failed (and why) — the session
// stops, and push() / start() / finish() return that error. Retrying is the
// sink's business (DASH-IF §5.3), before it gives up.
class UploadSink {
 public:
  virtual ~UploadSink() = default;
  virtual bool upload(Upload&& upload, std::string* error) = 0;
  // A sink that can also send an upload while its body is still being made (C1.18b).
  virtual StreamingUploadSink* streaming() { return nullptr; }
};

// C1.18b. A segment's chunks can leave as the segmenter makes them: the request
// starts when the segment starts, the body follows chunk by chunk, and it ends
// with the segment. The recorder then holds one chunk, not a whole segment, and
// the upload starts one chunk after the frames — not one segment. Manifests and
// CMAF headers still go through upload(): they are small and made whole.
// Several streamed uploads can be open at once (one per track).
class StreamingUploadSink : public UploadSink {
 public:
  StreamingUploadSink* streaming() override { return this; }
  // The request (method, path, content type, headers; the body empty). Returns an id for
  // body() and end(); 0 = failed (and why).
  virtual uint64_t begin(Upload&& head, std::string* error) = 0;
  virtual bool body(uint64_t id, const uint8_t* data, size_t size, std::string* error) = 0;
  virtual bool end(uint64_t id, std::string* error) = 0;
};

// The MIME type DASH-IF Table 6 gives a file extension ("" for one it does not list):
// .cmfv .init .mp4 .m4v .header -> video/mp4, .m4s -> video/iso.segment, .mpd -> application/dash+xml, ...
std::string content_type_for(const std::string& path);

// `path` as seen from the folder of `from` (both relative to the same root):
// relative_path("video.m3u8", "video/init.cmfv") == "video/init.cmfv",
// relative_path("video/index.m3u8", "video/init.cmfv") == "init.cmfv",
// relative_path("a/x.m3u8", "b/y.m4s") == "../b/y.m4s".
std::string relative_path(const std::string& from, const std::string& path);

// Replace $RepresentationID$ and $Number$ in a name template.
std::string expand(const std::string& name_template, const std::string& representation_id, uint64_t number);
// Replace only $RepresentationID$: "$RepresentationID$/segment_$Number$.m4s" -> "video/segment_$Number$.m4s".
std::string expand_id(const std::string& name_template, const std::string& representation_id);

// Where each file goes. Every name is relative to the publishing point and
// starts with `prefix`.
struct Naming {
  std::string prefix;  // "" or a folder ending in '/': "session_7/"
  std::string init = "$RepresentationID$/init.cmfv";               // CMAF header of a track
  std::string media = "$RepresentationID$/segment-$Number$.cmfv";  // a segment of a track
  std::string mpd = "manifest.mpd";                                // DASH manifest
  std::string multivariant = "master.m3u8";                        // HLS: lists the tracks
  std::string media_playlist = "$RepresentationID$.m3u8";          // HLS: one per track (DASH-IF §6.2.17)
};

// Interface-2: when the manifests are uploaded.
enum class ManifestUpdates {
  // After every segment, naming exactly the segments that exist; the last time
  // complete (HLS: ENDLIST; DASH: a static MPD). Always describes what is there.
  every_segment,
  // Once before the first segment — HLS: every playlist empty; DASH: a live MPD
  // with one nominal segment duration, from which players compute which segment
  // exists — and once complete after the last. For receivers that follow the
  // segments themselves.
  start_and_end,
};

// A media segment about to go out, for `on_segment`.
struct SegmentUpload {
  const std::string& track;          // the track's id
  uint32_t timescale;                // of the times in `segment`
  const mp4::SegmentInfo& segment;   // number, start, duration, ...
};

struct IngestConfig {
  Interface interface = Interface::cmaf;
  Method method = Method::put;
  Naming naming;
  // Segment duration, chunk duration, number of the first segment, styp.
  // (track_id and timescale are taken from each track.)
  mp4::SegmenterConfig segments;
  // Interface-1: post the MPD first, so the receiver learns the tracks and the
  // names (DASH-IF §6.2.2: SHOULD). It is not updated later.
  bool cmaf_mpd = true;
  // C1.25c — the MPD's SegmentTemplate with the track's id written in
  // (initialization="video/video.init", media="video/segment_$Number$.m4s") instead
  // of $RepresentationID$. The files keep their names; for a player both are the
  // same. Some receivers read the MPD to learn which files belong to a recording
  // and compare names literally, and refuse a segment "with no definition in the
  // MPD" otherwise. (A track id has no '$': add_track() allows letters,
  // digits and - . _ only, so the written-in id never reads as a variable.)
  bool mpd_names_expanded = false;
  // C1.25c — the last (static) MPD with one nominal segment duration
  // (SegmentTemplate@duration) instead of a SegmentTimeline, as FFmpeg writes it
  // (use_timeline=0) — only if every segment starts within a frame and a half of
  // its nominal place (a player that seeks by it lands where the media is): else the
  // MPD keeps its timeline. Keyframes on the grid make it exact
  // (RecorderConfig::keyframe_every_ms).
  bool mpd_final_nominal = false;
  // C1.25c — mimeType also on the Representation (the AdaptationSet keeps it), as FFmpeg writes it,
  // for receivers that read only the Representation's own attributes.
  bool mpd_mime_on_representation = false;
  // Interface-2.
  ManifestUpdates manifest_updates = ManifestUpdates::every_segment;
  hls::PlaylistType playlist_type = hls::PlaylistType::event;        // while the recording grows
  hls::PlaylistType final_playlist_type = hls::PlaylistType::event;  // the last upload
  // Called with every media segment just before it goes to the sink: a
  // protocol on top adds its own headers here.
  std::function<void(const SegmentUpload&, Upload&)> on_segment;

  // C1.15c — what the segments carry (see the top of this file).
  bool producer_times = true;  // prft before every moof, from start()'s pair of times
  bool mark_chunks = true;     // styp cmfl before every chunk but a segment's first
  bool mark_last = true;       // brand lmsg in the last segment's styp
  // The decode times given to start() and push() count from 1970-01-01T00:00:00Z
  // (ticks since the Unix epoch: capture time × timescale). The segment grid then
  // starts at 0, segments are numbered K = start / SegmentDuration (first_segment
  // is not used: no protocol that numbers from 1001 can use this), the first
  // segment may be shorter (it ends at the next grid point), and a live MPD says
  // availabilityStartTime 1970 (DASH-IF §6.2: SHOULD). Two encoders that also
  // place their keyframes on the grid then make the same segments.
  bool epoch_timeline = false;
  // C1.15c2 — input loss (see fill()).
  bool fill_gaps = true;    // push() after a jump in time fills the gap first
  bool mark_filler = true;  // brand slat in the styp of a segment made only of filler
  // C1.18b — send segments while they are being made, when the sink can
  // (StreamingUploadSink) and nothing needs the whole segment first: not with an
  // `on_segment` hook (Matter's HLS header carries the duration, known only at the
  // end — those segments go whole). lmsg then goes in-band, in the last chunk's styp
  // (the first one has left when finish() comes); slat is known at the start.
  bool stream_segments = true;
};

struct TrackConfig {
  std::string id;            // Representation@id / $RepresentationID$: letters, digits, '_', '-', '.'
  mp4::VideoTrackConfig video;  // track id, timescale, SPS, PPS -> the CMAF header
  uint32_t bandwidth = 0;    // peak bits per second (the encoder's configured bitrate)
  uint32_t frame_rate_milli = 0;     // frames per 1000 s, for the manifests; 0 = not stated
  uint32_t keyframe_interval_ms = 0; // the encoder's; 0 = not stated. Must divide SegmentDuration.
  // The encoder's average (target) bitrate, for btrt; 0 = the same as `bandwidth`.
  // (btrt's maximum is `bandwidth`; a value set in `video` itself wins.)
  uint32_t average_bitrate = 0;
  // video.avc3: the samples should carry SPS and PPS before every keyframe; a
  // keyframe that comes without them gets the track's SPS and PPS put in front.
};

// One recording to one publishing point. Use: add_track() for every track,
// start(), push() the frames of all tracks as they come, finish().
// Once an upload or the segmenter has failed, the session stays failed: every
// later call returns false with that first error. (A call in the wrong order
// only returns false.)
class IngestSession {
 public:
  IngestSession(const IngestConfig& config, UploadSink& sink);
  ~IngestSession();
  IngestSession(const IngestSession&) = delete;
  IngestSession& operator=(const IngestSession&) = delete;

  // False (and why) for a configuration that cannot work: a name template
  // without $RepresentationID$ (or, for segments, exactly one $Number$), a
  // path no receiver should get ('..', '?', '#', '$', a leading '/'), an
  // extension not in DASH-IF Table 6, segment settings out of range.
  static bool validate(const IngestConfig& config, std::string* error = nullptr);

  // Before start(). Writes the track's CMAF header. False for a bad or
  // duplicate id, or a header that cannot be written.
  bool add_track(const TrackConfig& track, std::string* error = nullptr);

  // The opening uploads (manifests that come first, the CMAF headers). Checks
  // first that the real names of all tracks never collide.
  // `first_decode_time`: the decode time of the first frame, in the tracks'
  // timescale — a DASH manifest states it (presentationTimeOffset).
  // `utc_ms`: the wall-clock time that frame was captured (ms since 1970, UTC) —
  // a live DASH manifest is anchored to it, and every prft counts from this
  // pair. On a device it needs a synchronised clock (SNTP). On an epoch timeline
  // both say the same; the session refuses them more than an hour apart.
  // All tracks must share one timescale (one video track, or several; audio
  // with its own clock comes with C1.28). DASH and the Interface-1 MPD describe
  // one track for now (one Representation per MpdWriter).
  bool start(uint64_t first_decode_time, int64_t utc_ms, std::string* error = nullptr);

  // One frame of track `track` (the order add_track() was called in). Segments
  // that become complete go out at once, with their manifests where the
  // interface asks for it. `utc_ms`: the wall-clock time now, for the
  // publishTime of a DASH manifest sent with them.
  // `contiguous` (C1.24a): the source says no frame is missing before this one (its frame counter
  // moved by one). A jump in time is then a long frame interval, not a gap: no filler, and no real
  // frames dropped after it. Without it, a jump of more than two frame times counts as a gap.
  bool push(size_t track, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, int64_t utc_ms,
            std::string* error = nullptr, bool contiguous = false);

  // No frame came: keep track `track` going with filler frames up to `until`
  // (a decode time; frames are made at the track's frame rate, each before
  // `until`). DASH-IF §6.2: on input loss the source SHALL go on with filler.
  // Call it from a timer while the camera is silent. What is made:
  //   - the rest of the current segment: the last picture again (P_Skip);
  //   - every further segment: a grey IDR, then repeats — marked slat.
  // Afterwards push() drops frames until a keyframe (the others refer to
  // pictures the decoder no longer holds) and puts filler in their place; that
  // keyframe starts a segment.
  // False (and why) for a stream the filler cannot be written for (see
  // mp4/filler.h: CABAC, interlaced, ...). `utc_ms`: the wall-clock time now.
  bool fill(size_t track, uint64_t until, int64_t utc_ms, std::string* error = nullptr);

  // The recording ends at `end_time` (gives every track's last frame its
  // duration): the last segments, then the closing manifests.
  bool finish(uint64_t end_time, int64_t utc_ms, std::string* error = nullptr);

  // C1.23b: the recording stops NOW (Matter: SetTransportStatus Inactive) — no last segment, no
  // filler: what is being made is dropped. Call it after the sink cancelled what it held. Then the
  // closing manifests (DASH: a static MPD; HLS: playlists with ENDLIST; Interface-1: none) name
  // only segments `arrived` says the receiver has: per track the unbroken run from the first, if
  // its header arrived. A segment after a missing one stays on the receiver, unnamed — after a stop
  // nothing more is sent to fill the hole. A track with none: no closing manifest (an empty list
  // is no recording). `kept`: how many of the first track's are named.
  bool abort(const std::function<bool(const std::string& path)>& arrived, int64_t utc_ms, size_t* kept = nullptr,
             std::string* error = nullptr);

  // A keyframe of track `track` at `decode_time` would end that track's current
  // segment (its grid point has come). For a protocol on top that may start
  // something new only between segments (Matter: a new session, C1.15e).
  bool segment_due(size_t track, uint64_t decode_time) const;

  size_t tracks() const;
  uint64_t uploads() const { return uploads_; }  // requests the sink accepted
  // Segments are sent while being made (C1.18b): stream_segments, a streaming sink,
  // and no on_segment hook.
  bool streaming() const;

  // What went wrong without stopping the session: a manifest already uploaded
  // that no longer matches the segments (a segment longer than the HLS target
  // duration; a segment off the live MPD's nominal grid). Each problem once.
  const std::vector<std::string>& problems() const { return problems_; }

  // C1.23a. A segment the uploader gave up (UploadSink: lost) is replaced by FILLER of the same
  // number and time span — a grey keyframe, then "nothing changed" frames, brand slat (DASH-IF:
  // "replacement content ... as valid CMAF segments") — so every manifest stays right and a player
  // shows a still picture instead of stalling on a 404. A few KB, uploaded at once. Works after
  // finish() too (a clip's last segments may be lost after it ended). False (and why) for a path
  // that is not one of this session's recent segments, or a stream filler cannot be written for
  // (CABAC ...): then the gap stays.
  bool replace_lost(const std::string& path, std::string* error = nullptr);

 private:
  struct Track;
  class Collector;
  bool fail(std::string* error, const std::string& text);
  bool send(std::string path, Bytes body);
  bool send(Upload&& upload);
  void segment_complete(Track& track, const mp4::SegmentInfo& info, Bytes&& bytes, bool streamed);
  void segment_start(Track& track, uint64_t number);
  bool send_segment(Track& track, const mp4::SegmentInfo& info, Bytes&& bytes, uint32_t timescale);
  void manifests_after_segment(Track& track, const mp4::SegmentInfo& info, const std::string& path, uint32_t timescale);
  void segment_bytes(Track& track, const uint8_t* data, size_t size);
  bool send_playlist(Track& track, bool final);
  bool send_multivariant();
  bool send_mpd(bool live_nominal, bool final);
  bool check_names(std::string* error) const;
  bool epoch_check(uint64_t first_decode_time, int64_t utc_ms, uint32_t timescale, std::string* error) const;
  bool push_frame(Track& track, const uint8_t* sample, size_t size, uint64_t decode_time, bool keyframe, bool real);
  void problem(const std::string& text);

  IngestConfig config_;
  UploadSink& sink_;
  std::vector<std::unique_ptr<Track>> tracks_;
  std::unique_ptr<dash::MpdWriter> mpd_;  // DASH, and Interface-1 with an MPD: the one track's segments
  bool started_ = false, finished_ = false, failed_ = false, aborted_ = false;
  bool multivariant_sent_ = false;
  bool nominal_mpd_out_ = false;  // a live MPD with one nominal duration is on the receiver
  bool drift_reported_ = false;   // ... and a segment off its grid was reported
  uint64_t uploads_ = 0;
  int64_t now_utc_ms_ = 0;
  uint64_t first_decode_time_ = 0;
  std::string error_;  // why the session failed (inside a segmenter callback)
  Bytes keyframe_;     // avc3: a keyframe with the parameter sets put in front
  std::vector<std::string> problems_;
  // C1.23a: the segment settings, and the recent segments by path — what replace_lost() needs.
  mp4::SegmenterConfig segment_config_;
  struct Recent {
    size_t track;
    mp4::SegmentInfo info;
  };
  std::map<std::string, Recent> recent_;
  std::deque<std::string> recent_order_;
};

}  // namespace wr::ingest
