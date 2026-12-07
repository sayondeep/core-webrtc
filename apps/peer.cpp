// peer — OUR C++ code takes the place of one browser: a camera a web page can call.
//
//   ./build/peer [port] [web root] [--call] [--stun host:port]... [--no-stun] [--relay]
//                [--video pattern|FILE.h264] [--pace MBIT/S] [--no-pace]
//                                                  (port 8080, serves ./web,
//                                                   STUN stun.l.google.com:19302,
//                                                   video: the test pattern, paced at 5 Mbit/s)
//   ESP32-P4: esp32/peer (same code, port 80, page served from flash)
//   open http://localhost:8080/call.html?role=viewer
//
//   button 1 "I send the offer"        -> we ANSWER Chrome's offer
//   button 2 "Ask the camera ..."      -> we write an OFFER, Chrome answers
//   --call                             -> we send an offer as soon as a viewer connects
//   --stun / --no-stun                 -> the ICE servers of this session (srflx candidates)
//   --relay                            -> transport policy "relay": no host/srflx at all
//   --video pattern                    -> Step 31: our encoder (Step 28) in its own thread, 320x180 at 30 fps
//   --video clip.h264                  -> an .h264 file, looped at its frame rate (Constrained Baseline!)
//   --video camera [--camera 1080p25|720p30] [--bitrate MBIT/S] [--qp MIN-MAX]
//                                      -> Step 37, on the board: the SC2336 through the hardware encoder;
//                                         pacing defaults to 5 x the bitrate
//   --video flash                      -> Step 36, on the board: the clip in the "clip" flash partition
//                                         (esp32/peer/make_clip.py); the SDP takes its level from the file's SPS
//   --pace 4 / --no-pace               -> pacing rate in Mbit/s / send every packet at once
//   (Step 32: once a second, also what the viewer's RTCP reports say: RTT, loss, jitter)
//   --gop N                            -> Step 33: the pattern's keyframe interval in frames (default 60)
//   --drop N                           -> Step 33: lose one RTP packet in N on purpose, at random (recovery test)
//   --no-pli                           -> Step 33: do not list PLI/FIR in the SDP and ignore them (to compare)
//   --no-nack                          -> Step 34: do not list NACK in the SDP, keep no history, resend nothing
//   --max-viewers N                    -> Step 38: serve at most N viewers at once (default 3); more pages
//                                         may connect, the camera answers them "out-of-resources"
//
// Since Step 17a this file holds no WebRTC logic. It only WIRES two parts
// (pc/parts.h) inside one program — the "together" flavour:
//
//     web page  <~ WebSocket ~>  harness::WsSignaling  <- Message ->  pc::LocalStreamer
//                                (the signaling part)                 (the streaming part:
//                                                                      PeerConnection: SDP + ICE)
//
// Every message that crosses between the two is printed here (the "tap").
// In Step 17b the same two parts run as two programs, joined by a link.
//
// What works: offer/answer in both directions (Step 14), candidate gathering
// and trickle (15), connectivity checks (16), nomination + consent (17) ->
// the page shows iceConnectionState "connected" and "ICE pair ... nominated=true".
// What does not work yet, and what you will see because of it:
//   - Chrome starts DTLS on the selected pair ("first byte 22 = DTLS") and
//     nobody answers: connectionState stays "connecting", then "failed".
//     The DTLS fingerprint in our SDP is a random placeholder (certificate: A5)

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "harness/ws_signaling.h"
#include "media/camera_source.h"
#include "media/encoder_source.h"
#include "media/file_source.h"
#include "media/frame_bus.h"
#include "video/pattern.h"
#include "http/http.h"
#include "pc/local_streamer.h"
#include "pc/parts.h"

using namespace wr;

// Print an SDP with a margin, so it stands out in the log.
static void print_sdp(const char* title, const std::string& text) {
  std::printf("---- %s (%zu bytes) ----\n", title, text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t eol = text.find("\r\n", pos);
    if (eol == std::string::npos) eol = text.size();
    std::printf("  | %s\n", text.substr(pos, eol - pos).c_str());
    pos = eol + 2;
  }
}

// The whole file, or nothing. The buffer is on the heap: a 64 kB array here
// in peer_main's frame overflowed the ESP32's 16 kB main-task stack at boot
// (Step 31) — the compiler reserves it even when the --video branch never runs.
static Bytes read_file(const std::string& path) {
  Bytes data;
  if (FILE* f = std::fopen(path.c_str(), "rb")) {
    std::vector<uint8_t> buf(65536);
    for (size_t n; (n = std::fread(buf.data(), 1, buf.size(), f)) > 0;) data.insert(data.end(), buf.data(), buf.data() + n);
    std::fclose(f);
  }
  return data;
}

#ifdef ESP_PLATFORM
// The board has no web/ folder: esp32/peer/main/main.cpp serves the page from flash.
http::Response embedded_file(const std::string& path);
// Step 36: the clip in the "clip" flash partition, memory-mapped (esp32/peer/main/main.cpp).
bool flash_clip(const uint8_t** data, size_t* len);
// Step 37: the board's camera with its hardware encoder (esp32/peer/main/main.cpp,
// esp32/components/wr_camera). mode "1080p25" or "720p30". *plid: the SPS's
// profile-level-id; *what: a line for the log.
std::unique_ptr<media::Camera> open_board_camera(const std::string& mode, uint32_t bitrate, int qp_min, int qp_max,
                                                 std::string* plid, std::string* what, std::string* error);
std::string board_camera_status();  // encode time, picture colour: for the per-second report
#endif

int peer_main(int argc, char** argv) {
  uint16_t port = 8080;
  std::string root = "web";
  bool call_on_connect = false;

  // What this device is, and the ICE servers and policy of its sessions. In a
  // browser this is the RTCPeerConnection configuration; on a Matter camera the
  // ICE servers arrive with each session (ICEServers, ICETransportPolicy).
  pc::Configuration config;
  config.media.push_back(pc::camera_video_capability());
  config.ice.stun_servers.push_back({"stun.l.google.com", 19302});
  bool stun_given = false;
  int positional = 0;
  std::string video = "pattern";  // Step 31
  std::string camera_mode = "1080p25";  // Step 37
  uint32_t camera_bitrate = 4'000'000;
  int qp_min = 0, qp_max = 0;  // 0: the camera's default
  bool pace_given = false;
  rtp::Pacer::Config pacing;
  // 5 Mbit/s, measured (Step 31, P4 + C5 over Wi-Fi, 14 s calls): unpaced, the
  // board's socket refused 17-29 packets and Chrome decoded NOTHING (every
  // keyframe lost a piece); at 10 Mbit/s still 2-51 lost; at 5 and 2.5, none.
  // Slower costs delay: a 92 kB keyframe waits ~150 ms at 5, ~300 ms at 2.5.
  pacing.rate_bps = 5'000'000;
  int gop = 60;            // Step 33
  uint32_t drop_one_in = 0;
  bool keyframe_requests = true;
  bool retransmission = true;  // Step 34
  size_t max_viewers = 3;      // Step 38
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--call") == 0) call_on_connect = true;
    else if (std::strcmp(argv[i], "--no-stun") == 0) config.ice.stun_servers.clear();
    else if (std::strcmp(argv[i], "--relay") == 0) config.ice.policy = ice::TransportPolicy::Relay;
    else if (std::strcmp(argv[i], "--video") == 0 && i + 1 < argc) video = argv[++i];
    else if (std::strcmp(argv[i], "--pace") == 0 && i + 1 < argc) pacing.rate_bps = uint32_t(std::atof(argv[++i]) * 1e6), pace_given = true;
    else if (std::strcmp(argv[i], "--camera") == 0 && i + 1 < argc) camera_mode = argv[++i];
    else if (std::strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) camera_bitrate = uint32_t(std::atof(argv[++i]) * 1e6);
    else if (std::strcmp(argv[i], "--qp") == 0 && i + 1 < argc) std::sscanf(argv[++i], "%d-%d", &qp_min, &qp_max);
    else if (std::strcmp(argv[i], "--no-pace") == 0) pacing.enabled = false;
    else if (std::strcmp(argv[i], "--gop") == 0 && i + 1 < argc) gop = std::atoi(argv[++i]);
    else if (std::strcmp(argv[i], "--drop") == 0 && i + 1 < argc) drop_one_in = uint32_t(std::atoi(argv[++i]));
    else if (std::strcmp(argv[i], "--max-viewers") == 0 && i + 1 < argc) max_viewers = size_t(std::atoi(argv[++i]));
    else if (std::strcmp(argv[i], "--no-pli") == 0) {
      auto& fb = config.media[0].codecs[0].rtcp_fb;
      fb.erase(std::remove_if(fb.begin(), fb.end(), [](const std::string& f) { return f != "nack"; }), fb.end());
      keyframe_requests = false;
    } else if (std::strcmp(argv[i], "--no-nack") == 0) {
      auto& fb = config.media[0].codecs[0].rtcp_fb;
      fb.erase(std::remove(fb.begin(), fb.end(), std::string("nack")), fb.end());
      retransmission = false;
    }
    else if (std::strcmp(argv[i], "--stun") == 0 && i + 1 < argc) {
      if (!stun_given) config.ice.stun_servers.clear();  // the first --stun replaces the default
      stun_given = true;
      std::string hp = argv[++i];
      size_t colon = hp.rfind(':');
      if (colon == std::string::npos) config.ice.stun_servers.push_back({hp, 3478});
      else config.ice.stun_servers.push_back({hp.substr(0, colon), uint16_t(std::atoi(hp.c_str() + colon + 1))});
    } else if (positional++ == 0) port = uint16_t(std::atoi(argv[i]));
    else root = argv[i];
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  EventLoop loop;

  // ---- the signaling part: a web page over WebSocket ---------------------------------------
  harness::WsSignaling signaling(loop, [&](const std::string& path) {
#ifdef ESP_PLATFORM
    (void)root;
    return embedded_file(path);
#else
    return http::file_response(root, path);
#endif
  });
  signaling.on_log = [](const std::string& s) { std::printf("signaling: %s\n", s.c_str()); };

  // ---- Step 31: the video. A source on a frame bus; the streamer attaches a
  // sender for the viewer once the connection is up, and the source runs only then.
  // Step 37: declared BEFORE the source, so it is destroyed after it (the
  // source's destructor stops the camera).
  std::unique_ptr<media::Camera> camera;
  media::CameraSource* camera_source = nullptr;
  std::unique_ptr<media::MediaSource> source;
  media::EncoderSource* encoder = nullptr;  // the pattern source, for its timing
  video::Frame picture;  // the encoder thread's current picture (its "camera buffer")
  h264::Picture pic{};
  if (video == "camera") {
#ifdef ESP_PLATFORM
    std::string plid, what, why;
    camera = open_board_camera(camera_mode, camera_bitrate, qp_min, qp_max, &plid, &what, &why);
    if (!camera) return std::printf("video camera: %s\n", why.c_str()), 1;
    // The SDP says what the encoder writes (its SPS), before any viewer comes.
    for (sdp::Codec& c : config.media[0].codecs) {
      size_t at = c.fmtp.find("profile-level-id=");
      if (c.is("H264") && at != std::string::npos) c.fmtp.replace(at + 17, 6, plid);
    }
    // Pace at 5 x the bitrate. Measured on the live camera (1080p25, 4 Mbit/s,
    // 5 GHz): at 2.5 x (libwebrtc's factor) keyframes waited up to ~0.6-1 s
    // in the pacer and Chrome froze 1-4 times in 20 s; at 5 x the longest
    // wait was 2 ms, Chrome's jitter buffer 87 ms, no freezes. (The rate
    // control overshoots by ~20 % and a camera IDR is 5-6 P-frames: the
    // pacer must clear one well inside a frame time.) Not measured on 2.4 GHz.
    if (!pace_given) pacing.rate_bps = camera_bitrate * 5;
    media::CameraSource::Options co;
    co.core = 1;  // away from Wi-Fi and the network loop on CPU 0
    auto cs = std::make_unique<media::CameraSource>(loop, *camera, co);
    camera_source = cs.get();
    source = std::move(cs);
    std::printf("video: %s, %.1f Mbit/s, profile-level-id %s, paced at %.1f Mbit/s\n", what.c_str(), camera_bitrate / 1e6,
                plid.c_str(), pacing.rate_bps / 1e6);
#else
    (void)camera_bitrate, (void)pace_given, (void)qp_min, (void)qp_max;
    return std::printf("--video camera: only on the board\n"), 1;
#endif
  } else if (video == "pattern") {
    media::EncoderSource::Options o;
    o.encoder.width = 320;
    o.encoder.height = 180;
    o.encoder.keyframe_interval = gop > 0 ? gop : 60;  // 60: every 2 s; plus one on request (join, PLI, FIR)
    o.stack_bytes = 16384;
    o.core = 1;  // ESP32-P4: away from Wi-Fi and the network loop on CPU 0 (ignored on the desktop)
    auto es = std::make_unique<media::EncoderSource>(loop, o, [&](uint32_t n) -> const h264::Picture& {
      picture = video::test_pattern(320, 180, int(n));
      pic = h264::Picture{picture.width, picture.height, picture.y.data(), picture.u.data(), picture.v.data(),
                          picture.width, picture.cw()};
      return pic;
    });
    encoder = es.get();
    source = std::move(es);
    std::printf("video: the test pattern through our encoder (Step 28), 320x180, 30 fps, a keyframe every %d frames\n",
                o.encoder.keyframe_interval);
  } else {
    Bytes clip;
    if (video == "flash") {
#ifdef ESP_PLATFORM
      const uint8_t* p = nullptr;
      size_t n = 0;
      if (!flash_clip(&p, &n)) return std::printf("video flash: no clip in the \"clip\" partition (esp32/peer/make_clip.py)\n"), 1;
      clip.assign(p, p + n);  // into RAM (PSRAM): FileSource owns its bytes
#else
      return std::printf("--video flash: only on the board\n"), 1;
#endif
    } else {
      clip = read_file(video);
    }
    // Step 36: the SDP says what this stream is (its SPS's profile and level).
    if (pc::use_profile_level_of(config.media[0], clip.data(), clip.size()))
      std::printf("video: profile-level-id %s, from the stream's SPS\n", pc::h264_profile_level_id(clip.data(), clip.size()).c_str());
    auto fs = std::make_unique<media::FileSource>(loop, std::move(clip));
    if (!fs->ok()) return std::printf("video %s: %s\n", video.c_str(), fs->error().c_str()), 1;
    std::printf("video: %s, %zu frames at %.2f fps, looped\n", video.c_str(), fs->frame_count(), fs->fps());
    source = std::move(fs);
  }
  media::FrameBus bus(source.get());

  // ---- the streaming part: PeerConnection (SDP + ICE, DTLS, SRTP, video) -------------------------
  pc::LocalStreamer streamer(loop, config);
  streamer.set_video(&bus, pacing);
  streamer.set_keyframe_requests(keyframe_requests);
  streamer.set_retransmission(retransmission);
  streamer.set_max_sessions(max_viewers);
  if (drop_one_in) {
    streamer.set_loss_simulation(drop_one_in);
    std::printf("video: losing one RTP packet in %u on purpose, at random (--drop)\n", unsigned(drop_one_in));
  }
  streamer.on_log = [](const std::string& s) { std::printf("   %s\n", s.c_str()); };
  // Step 38: every line about a session says which one ("#4711").
  streamer.on_ice_connection_state = [&](pc::SessionId id, ice::State s) {
    const pc::LocalStreamer::Session* session = streamer.session(id);
    const ice::Agent* agent = session && session->peer_connection() ? session->peer_connection()->ice_agent() : nullptr;
    if (s == ice::State::Connected && agent && agent->selected()) {
      std::printf("#%u ICE CONNECTED: selected pair %s, we are %s\n", unsigned(id), agent->describe(*agent->selected()).c_str(),
                  ice::role_name(agent->role()));
    } else if (s == ice::State::Failed) {
      std::printf("#%u ICE FAILED: no working pair, or consent expired (the viewer is gone) -> stop sending\n", unsigned(id));
    }
  };
  // Step 20: "connected" = ICE has a path AND the DTLS handshake is done.
  streamer.on_connection_state = [&](pc::SessionId id, pc::ConnectionState s) {
    const pc::LocalStreamer::Session* session = streamer.session(id);
    const pc::PeerConnection* pc = session ? session->peer_connection() : nullptr;
    const dtls::Transport* d = pc ? pc->dtls() : nullptr;
    if (s == pc::ConnectionState::Connected && d)
      std::printf("#%u DTLS CONNECTED (%s, %s): %s, %s, SRTP profile 0x%04x, handshake %lld ms\n", unsigned(id), dtls::role_name(d->role()),
                  d->role() == dtls::Role::Client ? "we sent the ClientHello" : "the viewer sent the ClientHello",
                  d->result().version.c_str(), d->result().cipher_suite.c_str(), unsigned(d->result().srtp_profile),
                  static_cast<long long>(d->result().handshake_ms));
    else if (s == pc::ConnectionState::Failed)
      std::printf("#%u CONNECTION FAILED%s%s\n", unsigned(id), d && !d->error().empty() ? ": " : "", d ? d->error().c_str() : "");
  };
  streamer.on_session_ended = [&](pc::SessionId id, pc::EndReason why) {
    std::printf("#%u SESSION ENDED (%s): %zu viewer(s) left\n", unsigned(id), pc::reason_name(why), streamer.session_count());
  };

  // ---- together: wire them, and watch every message that crosses ---------------------------------
  pc::connect(signaling, streamer, [](bool to_streamer, const pc::Message& m) {
    const char* arrow = to_streamer ? "<-" : "->";  // as seen from the camera: <- received, -> sent
    switch (m.type) {
      case pc::MessageType::Offer:
      case pc::MessageType::Answer:
        std::printf("\n#%u %s %s\n", unsigned(m.session), arrow, pc::type_name(m.type));
        print_sdp(to_streamer ? "their SDP" : "our SDP", m.sdp);
        break;
      case pc::MessageType::Candidate:
        std::printf("#%u %s candidate %s\n", unsigned(m.session), arrow, m.candidate.candidate.c_str());
        break;
      case pc::MessageType::Bye:
        std::printf("#%u %s bye (%s)\n", unsigned(m.session), arrow, pc::reason_name(m.reason));
        break;
      default:
        std::printf("#%u %s %s\n", unsigned(m.session), arrow, pc::type_name(m.type));
    }
  });

  signaling.on_viewer_joined = [&](pc::SessionId id) {
    std::printf("#%u viewer connected (%zu page(s) open)\n", unsigned(id), signaling.viewers());
    if (call_on_connect) streamer.call(id);  // flow 3: the camera starts the session
  };
  signaling.on_viewer_left = [&](pc::SessionId id) {
    std::printf("#%u viewer left (%zu page(s) open)\n", unsigned(id), signaling.viewers());
  };

  // Once a second while video flows: what left, and what the pacer did.
  // Step 38: one block per session (counted per session id: a new
  // session starts from 0), and the camera's own lines once.
  struct Last {
    uint64_t packets = 0, bytes = 0, frames = 0;
  };
  std::map<pc::SessionId, Last> last;
  std::function<void()> report = [&] {
    bool any = false;
    std::map<pc::SessionId, Last> now;
    for (pc::SessionId id : streamer.session_ids()) {
      const pc::LocalStreamer::Session* session = streamer.session(id);
      const rtp::VideoSender* vs = session->video_sender();
      if (!vs) continue;
      any = true;
      const Last& l = last[id];
      const rtp::Pacer* pq = session->pacer();
      std::printf("#%u video: %3llu frames/s, %4llu packets/s, %6.0f kbit/s | pacer: queue %zu, longest wait %lld ms, "
                  "biggest burst %zu packets in %lld ms, %llu refused by the socket | SRTP %.0f us, send %.0f us per packet\n",
                  unsigned(id), (unsigned long long)(vs->frames() - l.frames), (unsigned long long)(vs->packets() - l.packets),
                  (vs->bytes() - l.bytes) * 8 / 1000.0, pq->queued_packets(), (long long)pq->max_wait_ms(),
                  pq->max_burst(), (long long)pacing.interval_ms, (unsigned long long)pq->send_failures(),
                  session->srtp_us_per_packet(), session->send_us_per_packet());
      // Step 32: what the viewer's receiver reports say about our stream.
      if (const rtp::RtcpReporter* rc = session->rtcp()) {
        const rtp::RtcpReporter::Remote& r = rc->remote();
        const rtp::RtcpReporter::Counters& n = rc->counters();
        if (r.valid)
          std::printf("       rtcp: viewer says RTT %s ms (min %s), lost %.1f%% (total %d), jitter %.2f ms, "
                      "highest seq %u | SR sent %llu, RTCP in %llu (PLI %llu, NACK %llu, TWCC %llu, REMB %llu)\n",
                      r.rtt_us >= 0 ? std::to_string(r.rtt_us / 1000.0).substr(0, 5).c_str() : "?",
                      rc->min_rtt_us() >= 0 ? std::to_string(rc->min_rtt_us() / 1000.0).substr(0, 5).c_str() : "?",
                      r.fraction_lost * 100, int(r.cumulative_lost), r.jitter_ms,
                      unsigned(r.highest_seq), (unsigned long long)n.sender_reports, (unsigned long long)n.received,
                      (unsigned long long)n.pli, (unsigned long long)n.nack_messages, (unsigned long long)n.twcc,
                      (unsigned long long)n.remb);
        if (const rtp::KeyframeRequests* k = session->keyframe_requests())
          std::printf("       keyframe: %llu requests -> %llu passed on (%llu deferred, %llu already coming, %llu stale), "
                      "%llu keyframes sent (last answer %lld ms after the request), %llu packets dropped on purpose\n",
                      (unsigned long long)k->counters().requests, (unsigned long long)k->counters().forwarded,
                      (unsigned long long)k->counters().deferred, (unsigned long long)k->counters().already_coming,
                      (unsigned long long)k->counters().stale, (unsigned long long)k->counters().keyframes,
                      (long long)k->counters().last_response_ms,
                      (unsigned long long)session->dropped_on_purpose());
        if (const rtp::PacketHistory* h = session->packet_history())
          std::printf("       nack: %llu NACKs, %llu packets asked for -> %llu resent, %llu not in the history, "
                      "%llu too soon, %llu over budget | history %zu packets, %zu kB\n",
                      (unsigned long long)session->nack_messages(), (unsigned long long)h->counters().requested,
                      (unsigned long long)h->counters().resent, (unsigned long long)h->counters().not_found,
                      (unsigned long long)h->counters().too_soon, (unsigned long long)h->counters().rate_limited,
                      h->packets(), h->bytes() / 1024);
        else
          std::printf("       rtcp: SR sent %llu, no report about our stream yet (RTCP in %llu)\n",
                      (unsigned long long)n.sender_reports, (unsigned long long)n.received);
      }
      now[id] = Last{vs->packets(), vs->bytes(), vs->frames()};
    }
    last = now;  // ended sessions are forgotten
    if (any) {
      if (camera_source)
        std::printf("       camera: %u frames, %u pictures dropped (loop behind), %u misses, %u keyframe requests, "
                    "%.1f ms dequeue -> frame%s\n",
                    unsigned(camera_source->frames_posted()), unsigned(camera_source->pictures_dropped()),
                    unsigned(camera_source->misses()), unsigned(camera_source->keyframe_requests()),
                    camera_source->last_frame_us() / 1000.0,
#ifdef ESP_PLATFORM
                    board_camera_status().c_str()
#else
                    ""
#endif
        );
      if (encoder)
        std::printf("       encoder: %.1f ms to draw + encode the last picture, %u pictures dropped\n",
                    encoder->last_frame_us() / 1000.0, unsigned(encoder->frames_dropped()));
    }
    loop.add_timer(1000, report);
  };
  loop.add_timer(1000, report);

  if (!signaling.listen(port)) return 1;
  std::printf("peer (a camera) on http://localhost:%u/call.html?role=viewer\n", port);

  loop.run();
  return 0;
}

#ifndef ESP_PLATFORM
int main(int argc, char** argv) { return peer_main(argc, argv); }
#endif
