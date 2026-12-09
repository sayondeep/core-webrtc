/*
 * CoreRTC: the RainMaker camera's own stack (see corertc_camera.h).
 *
 * The two PARTS of pc/parts.h, each in its own task with its own event loop:
 *
 *   SIGNALING part   task "corertc_sig", core 0      STREAMING part   task "corertc", core 1
 *   the KVS control plane (R3c: HTTPS)               pc::LocalStreamer: SDP, ICE, DTLS,
 *   the channel's WebSocket (R4b: TLS)               SRTP, RTP, pacing, sending
 *   kvs::MasterSignaling: viewers <-> sessions       the frame bus (frames in from the camera)
 *
 *   the camera thread (R5b), core 0: waits for the hardware encoder's next
 *   frame and posts it to the streamer's loop (a pointer, not a copy)
 *                         ---- pc::Message, posted to the other loop ---->
 *                         <---------------------------------------------
 *
 * Why two loops: this camera has no recorder, so core 0 has room (in the Matter
 * camera it carries Matter and the Push AV uploads), and a TLS handshake to AWS
 * (a reconnect, new TURN servers every few minutes) costs tens of milliseconds
 * of CPU: on the media loop that would be video standing still. The parts only
 * exchange messages (Step 17), so the hop between them is one post() each way.
 * RainMaker's task only hands over what we need.
 */

#include "corertc_camera.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include "aws/roots.h"
#include "core/loop.h"
#include "kvs/control_plane.h"
#include "kvs/master_signaling.h"
#include "kvs/signaling_channel.h"
#include "media/camera_source.h"
#include "media/frame_bus.h"
#include "pc/local_streamer.h"
#include "wr_camera.h"

namespace {

const char *TAG = "corertc";

// Which core does what (Step R5b; R5c measures each choice and keeps or drops it).
// This camera has no recorder, so core 0 has room that the Matter camera does not.
constexpr int kMediaCore = 1;      // the streamer's loop: the bottleneck, alone on its core
constexpr int kSignalingCore = 0;  // KVS HTTPS, WebSocket, TLS, JSON
constexpr int kCameraCore = 0;     // the capture thread (the Matter camera: core 1, ~10 % of it)
// How many viewers at once. The stack's default is 3 (Step 38: core 0 and the
// air were the limits then). Measured here (R5c, 1080p25 at 4 Mbit/s each, with
// esp-hosted 3.1.0): 4 viewers get 24.4 fps; 5 get 23.0 fps with the media loop's
// core at 87-96 %, and the camera thread drops 3.5 pictures a second for it. A
// sixth would only take frame rate from the other five.
constexpr size_t kMaxViewers = 5;

// What RainMaker handed over, copied: its strings live only during the callback.
struct Start {
    std::string channel_name;
    std::string region;
    wr::aws::Credentials credentials;
    uint32_t valid_seconds = 0;
};

// One per camera, alive as long as the tasks. Each half is touched only by its
// own task; what crosses is a copied pc::Message inside a post().
struct Camera {
    Start start;

    // ---- the signaling part (task "corertc_sig", core 0)
    wr::EventLoop sig_loop;
    wr::kvs::Channel channel;                               // from the control plane (R3c)
    std::unique_ptr<wr::kvs::ControlPlane> control;
    std::unique_ptr<wr::kvs::SignalingChannel> signaling;  // the open WebSocket (R4b)
    wr::kvs::MasterSignaling master;                       // KVS viewers <-> our sessions (R5a)
    int64_t opened_ms = 0;

    // ---- the streaming part (task "corertc", core 1)
    wr::EventLoop media_loop;
    std::unique_ptr<wr_camera::P4Camera> camera;        // the sensor and the hardware encoder (R5b)
    std::unique_ptr<wr::media::CameraSource> source;    // its capture thread
    std::unique_ptr<wr::media::FrameBus> bus;           // frames to every viewer's sender
    std::unique_ptr<wr::pc::LocalStreamer> streamer;
    uint32_t bitrate = 0;
    uint64_t last_published = 0;
    uint32_t last_dropped = 0, last_misses = 0;  // the camera thread's counters (R5c)
    std::map<wr::pc::SessionId, uint64_t> last_bytes;   // per viewer, for the status line

    void status();

    void wire();
    void join();
    void listen();
    void on_message(const wr::kvs::Incoming &m);
    void start_streamer();
};

// The lines of an SDP that say what is negotiated (the whole text is 1-5 kB).
void log_sdp_outline(const std::string &sdp)
{
    static const char *const keep[] = {"m=",          "a=group:",    "a=mid:",      "a=sendonly", "a=recvonly", "a=sendrecv",
                                       "a=inactive",  "a=setup:",    "a=rtpmap:",   "a=fmtp:",    "a=ice-options:",
                                       "a=candidate:"};
    for (size_t at = 0; at < sdp.size();) {
        size_t end = sdp.find('\n', at);
        if (end == std::string::npos) end = sdp.size();
        std::string line = sdp.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        for (const char *k : keep) {
            if (line.compare(0, std::strlen(k), k) == 0) {
                ESP_LOGI(TAG, "    %s", line.c_str());
                break;
            }
        }
        at = end + 1;
    }
}

// The hop between the parts: each message is copied and handed to the other
// part's loop. pc::connect() (pc/parts.h) with a thread boundary in the middle.
void Camera::wire()
{
    master.on_log = [](const std::string &line) { ESP_LOGI(TAG, "signaling: %s", line.c_str()); };
    master.send_text = [this](const std::string &text) { return signaling && signaling->send(text); };
    master.on_message = [this](const wr::pc::Message &m) {  // on the signaling loop
        media_loop.post([this, m] { streamer->handle(m); });
    };
}

// Step R3c: the three control-plane calls.
void Camera::join()
{
    wr::kvs::ControlPlane::Config config;
    config.region = start.region;
    config.channel_name = start.channel_name;
    config.credentials = start.credentials;
    config.trust_roots.push_back(wr::aws::amazon_root_ca1());
    config.log = [](const std::string &line) { ESP_LOGI(TAG, "%s", line.c_str()); };

    control = std::make_unique<wr::kvs::ControlPlane>(sig_loop, config);
    const int64_t t0 = wr::EventLoop::now_ms();
    ESP_LOGI(TAG, "KVS signaling: joining channel %s in %s (credentials valid for %u s)", config.channel_name.c_str(),
             config.region.c_str(), (unsigned)start.valid_seconds);
    control->start([this, t0](bool ok, const wr::kvs::Channel &c, const std::string &error) {
        const long long ms = (long long)(wr::EventLoop::now_ms() - t0);
        if (!ok) {
            ESP_LOGE(TAG, "KVS signaling: failed after %lld ms: %s", ms, error.c_str());
            return;
        }
        channel = c;
        ESP_LOGI(TAG, "KVS signaling: ready in %lld ms: %u TURN server(s), WebSocket %s", ms,
                 (unsigned)channel.ice_servers.size(), channel.wss_endpoint.c_str());

        // The streamer cannot know the ICE servers itself: they come through
        // signaling (pc::MessageType::IceServers). KVS's STUN server tells the
        // camera its public address (a "srflx" candidate): with it a viewer on
        // another network can reach us through most home routers. The TURN
        // servers (relays, for the routers where that fails) wait for Step 48.
        wr::pc::Message servers;
        servers.type = wr::pc::MessageType::IceServers;
        servers.stun_servers.push_back({"stun.kinesisvideo." + start.region + ".amazonaws.com", 443});
        media_loop.post([this, servers] { streamer->handle(servers); });
        listen();
    });
}

// Step R4b: the channel's WebSocket, as master. From here on the service
// delivers every viewer's messages to us.
void Camera::listen()
{
    wr::kvs::SignalingChannel::Config config;
    config.wss_endpoint = channel.wss_endpoint;
    config.channel_arn = channel.arn;
    config.region = start.region;
    config.credentials = start.credentials;
    config.trust_roots.push_back(wr::aws::amazon_root_ca1());

    wr::kvs::SignalingChannel::Events ev;
    const int64_t t0 = wr::EventLoop::now_ms();
    ev.on_open = [this, t0] {
        opened_ms = wr::EventLoop::now_ms();
        ESP_LOGI(TAG, "KVS signaling: listening on the channel as master (WebSocket open in %lld ms). "
                      "Open live view in the app.", (long long)(opened_ms - t0));
    };
    ev.on_message = [this](const wr::kvs::Incoming &m) { on_message(m); };
    ev.on_bad_message = [](const std::string &why) { ESP_LOGW(TAG, "KVS signaling: unreadable message: %s", why.c_str()); };
    ev.on_closed = [this](const std::string &why) {
        ESP_LOGW(TAG, "KVS signaling: the WebSocket closed after %lld s: %s. Again in 5 s.",
                 opened_ms ? (long long)((wr::EventLoop::now_ms() - opened_ms) / 1000) : 0LL, why.c_str());
        opened_ms = 0;
        // Sessions that are streaming go on: media never passed through here.
        // A new connection needs a newly signed URL: a new object, made from a
        // timer (never from inside the old one's own callback). R6 adds renewing
        // the credentials, which expire after an hour.
        sig_loop.add_timer(5000, [this] { listen(); });
    };
    signaling = std::make_unique<wr::kvs::SignalingChannel>(sig_loop, config, ev);
    signaling->open();
}

// What arrives on the channel. Offers and candidates go to the streamer through
// `master` (R5a); the service's own notices are logged.
void Camera::on_message(const wr::kvs::Incoming &m)
{
    using Type = wr::kvs::Incoming::Type;
    switch (m.type) {
    case Type::offer:
        ESP_LOGI(TAG, "KVS signaling: SDP_OFFER from viewer \"%s\", %u bytes:", m.sender.c_str(), (unsigned)m.sdp.size());
        log_sdp_outline(m.sdp);
        master.handle(m, wr::EventLoop::now_ms());
        break;
    case Type::candidate:
        ESP_LOGI(TAG, "KVS signaling: ICE_CANDIDATE from \"%s\": %s", m.sender.c_str(),
                 m.candidate.empty() ? "(end of candidates)" : m.candidate.c_str());
        master.handle(m, wr::EventLoop::now_ms());
        break;
    case Type::status:  // the service's verdict on something we sent
        ESP_LOGW(TAG, "KVS signaling: STATUS_RESPONSE for \"%s\": %s %s: %s", m.correlation_id.c_str(),
                 m.status_code.c_str(), m.error_type.c_str(), m.description.c_str());
        break;
    default:
        ESP_LOGI(TAG, "KVS signaling: %s from \"%s\" (%u payload bytes)", m.type_name.c_str(), m.sender.c_str(),
                 (unsigned)m.payload.size());
        break;
    }
}

// The streaming part: the camera, the frame bus, and the streamer that
// negotiates, connects (ICE, DTLS) and sends the frames as SRTP.
void Camera::start_streamer()
{
    // Step 37's camera: SC2336 at 1080p25 through the P4's hardware H.264
    // encoder, 4 Mbit/s, a keyframe every 2 s (wr_camera::Config's defaults).
    wr_camera::Config cc;
    bitrate = cc.bitrate;
    std::string why;
    camera = wr_camera::P4Camera::open(cc, &why);
    if (camera) {
        wr::media::CameraSource::Options co;
        co.core = kCameraCore;
        source = std::make_unique<wr::media::CameraSource>(media_loop, *camera, co);
        // The bus starts the camera with the first viewer and stops it with the
        // last: no viewer, no capture, no encoding.
        bus = std::make_unique<wr::media::FrameBus>(source.get());
        ESP_LOGI(TAG, "camera %dx%d at %d fps, %.1f Mbit/s, profile-level-id %s (capture thread on core %d)", cc.width,
                 cc.height, cc.fps, cc.bitrate / 1e6, camera->profile_level_id().c_str(), kCameraCore);
    } else {
        ESP_LOGE(TAG, "camera: %s. Viewers will connect but get no picture.", why.c_str());
    }

    wr::pc::Configuration config;
    config.media.push_back(wr::pc::camera_video_capability());
    // The level the encoder really writes (Step 36), so the answer tells the truth.
    if (camera) {
        for (wr::sdp::Codec &c : config.media[0].codecs) {
            size_t at = c.fmtp.find("profile-level-id=");
            if (c.is("H264") && at != std::string::npos) c.fmtp.replace(at + 17, 6, camera->profile_level_id());
        }
    }
    // ACCEPT the viewer's audio section, send nothing on it (until Step 42), as
    // in esp32/matter_camera: SmartThings' player froze after 3 frames when the
    // audio section was rejected, and the KVS SDK on this board (no microphone)
    // always answers audio too. Opus, send only, the video's stream and CNAME.
    {
        wr::sdp::MediaCapability audio;
        audio.kind = "audio";
        audio.can_send = true;
        audio.can_recv = false;
        wr::sdp::Codec opus;
        opus.payload_type = 111;
        opus.name = "opus";
        opus.clock_rate = 48000;
        opus.channels = 2;
        opus.fmtp = "minptime=10;useinbandfec=1";
        audio.codecs.push_back(opus);
        uint8_t r[4];
        esp_fill_random(r, sizeof r);
        audio.ssrc = uint32_t(r[0]) << 24 | uint32_t(r[1]) << 16 | uint32_t(r[2]) << 8 | r[3];
        audio.cname = config.media[0].cname;
        audio.msid = "wr-stream wr-audio";
        config.media.push_back(audio);
    }
    streamer = std::make_unique<wr::pc::LocalStreamer>(media_loop, config);
    streamer->set_max_sessions(kMaxViewers);
    if (bus) {
        // Pacing at 2.5 x the bitrate (libwebrtc's factor), and the encoder
        // follows the link between 2 Mbit/s and the configured rate: both as
        // measured for this board's P4 -> C5 -> air path in the Matter camera
        // (Steps 39, 39b).
        wr::rtp::Pacer::Config pacing;
        pacing.rate_bps = cc.bitrate * 5 / 2;
        streamer->set_video(bus.get(), pacing);
        streamer->set_bitrate_range(2'000'000, cc.bitrate);
    }
    streamer->on_log = [](const std::string &s) { std::printf("   %s\n", s.c_str()); };
    streamer->on_message = [this](const wr::pc::Message &m) {  // on the media loop
        if (m.type == wr::pc::MessageType::Answer) {
            ESP_LOGI(TAG, "#%u our answer, %u bytes:", unsigned(m.session), (unsigned)m.sdp.size());
            log_sdp_outline(m.sdp);
        } else if (m.type == wr::pc::MessageType::Candidate) {
            ESP_LOGI(TAG, "#%u our candidate: %s", unsigned(m.session), m.candidate.candidate.c_str());
        } else if (m.type == wr::pc::MessageType::Bye) {
            ESP_LOGI(TAG, "#%u ended by the streamer: %s", unsigned(m.session), wr::pc::reason_name(m.reason));
        }
        sig_loop.post([this, m] { master.send(m); });
    };
    streamer->on_ice_connection_state = [](wr::pc::SessionId id, wr::ice::State st) {
        ESP_LOGI(TAG, "#%u ICE %s", unsigned(id), wr::ice::state_name(st));
    };
    streamer->on_connection_state = [](wr::pc::SessionId id, wr::pc::ConnectionState st) {
        ESP_LOGI(TAG, "#%u connection %s", unsigned(id), wr::pc::state_name(st));
    };
}

// Every 5 s while somebody watches, on the media loop: frames from the camera,
// and per viewer what was sent and what the pacer holds.
void Camera::status()
{
    media_loop.add_timer(5000, [this] { status(); });
    if (!bus || streamer->session_count() == 0) {
        last_bytes.clear();
        last_published = bus ? bus->frames_published() : 0;
        return;
    }
    const uint64_t published = bus->frames_published();
    std::string line;
    for (wr::pc::SessionId id : streamer->session_ids()) {
        const wr::pc::LocalStreamer::Session *s = streamer->session(id);
        if (!s || !s->video_sender() || !s->pacer()) continue;
        const uint64_t bytes = s->video_sender()->bytes();
        const uint64_t before = last_bytes.count(id) ? last_bytes[id] : bytes;
        last_bytes[id] = bytes;
        char item[160];
        std::snprintf(item, sizeof item, " | #%u %.2f Mbit/s, %llu frames, pacer %u queued %llu dropped %llu busy, %llu resent",
                      unsigned(id), double(bytes - before) * 8 / 5e6, (unsigned long long)s->video_sender()->frames(),
                      (unsigned)s->pacer()->queued_packets(), (unsigned long long)s->pacer()->dropped(),
                      (unsigned long long)s->pacer()->busy(), (unsigned long long)s->resends_sent());
        line += item;
    }
    // Pictures the camera thread took and threw away because the loop was 4 frames
    // behind (CameraSource::max_in_flight): the media loop's own limit. Misses: the
    // camera delivered nothing (the sensor/ISP side).
    const uint32_t dropped = source ? source->pictures_dropped() : 0;
    const uint32_t misses = source ? source->misses() : 0;
    ESP_LOGI(TAG, "video: %.1f fps from the camera (%.1f/s dropped: loop behind, %.1f/s missed), %u viewer(s)%s",
             double(published - last_published) / 5.0, double(dropped - last_dropped) / 5.0,
             double(misses - last_misses) / 5.0, (unsigned)streamer->session_count(), line.c_str());
    last_published = published;
    last_dropped = dropped, last_misses = misses;
}

// Every 5 s: how busy each core is (FreeRTOS run-time counters: the share NOT
// spent in IDLE0 / IDLE1), the tasks above 3 % of a core with the core they are
// pinned to ("*" = either), and free memory. As in esp32/matter_camera: the
// tool for deciding which task belongs on which core (R5c).
void report_task(void *)
{
    struct Seen {
        UBaseType_t number;
        uint32_t runtime;
    };
    static Seen seen[56];
    size_t seen_n = 0;
    uint32_t last_idle[2] = {0, 0}, last_total = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        static TaskStatus_t tasks[56];
        configRUN_TIME_COUNTER_TYPE total = 0;
        UBaseType_t n = uxTaskGetSystemState(tasks, 56, &total);
        uint32_t idle[2] = {last_idle[0], last_idle[1]};
        for (UBaseType_t i = 0; i < n; i++) {
            if (std::strcmp(tasks[i].pcTaskName, "IDLE0") == 0) idle[0] = uint32_t(tasks[i].ulRunTimeCounter);
            if (std::strcmp(tasks[i].pcTaskName, "IDLE1") == 0) idle[1] = uint32_t(tasks[i].ulRunTimeCounter);
        }
        const double dt = double(uint32_t(total) - last_total);
        if (dt > 0 && last_total != 0) {
            std::string line = "tasks:";
            for (UBaseType_t i = 0; i < n; i++) {
                if (std::strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) continue;
                uint32_t before = uint32_t(tasks[i].ulRunTimeCounter);
                for (size_t k = 0; k < seen_n; k++)
                    if (seen[k].number == tasks[i].xTaskNumber) before = seen[k].runtime;
                const double pct = 100.0 * double(uint32_t(tasks[i].ulRunTimeCounter) - before) / dt;
                if (pct < 3) continue;
                const BaseType_t core = xTaskGetCoreID(tasks[i].xHandle);
                char item[48];
                std::snprintf(item, sizeof item, " %s %.0f%% (%s)", tasks[i].pcTaskName, pct,
                              core == tskNO_AFFINITY ? "*" : (core == 0 ? "0" : "1"));
                line += item;
            }
            ESP_LOGI(TAG, "cpu: core 0 %.0f %%, core 1 %.0f %% | internal RAM free %u kB (lowest %u kB) | PSRAM free %u kB (lowest %u kB)",
                     100.0 * (1 - (idle[0] - last_idle[0]) / dt), 100.0 * (1 - (idle[1] - last_idle[1]) / dt),
                     unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                     unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024));
            ESP_LOGI(TAG, "%s", line.c_str());
        }
        seen_n = 0;
        for (UBaseType_t i = 0; i < n && seen_n < 56; i++) seen[seen_n++] = {tasks[i].xTaskNumber, uint32_t(tasks[i].ulRunTimeCounter)};
        last_idle[0] = idle[0], last_idle[1] = idle[1], last_total = uint32_t(total);
    }
}

void signaling_task(void *arg)
{
    Camera *camera = static_cast<Camera *>(arg);
    camera->join();
    camera->sig_loop.run();  // forever
    vTaskDelete(nullptr);
}

void media_task(void *arg)
{
    Camera *camera = static_cast<Camera *>(arg);
    camera->start_streamer();
    camera->status();
    ESP_LOGI(TAG, "streamer ready, up to %u viewers", (unsigned)camera->streamer->max_sessions());
    camera->media_loop.run();  // forever; messages posted before this point are waiting in it
    vTaskDelete(nullptr);
}

}  // namespace

extern "C" void corertc_camera_start(const rmaker_camera_kvs_info_t *info)
{
    Camera *camera = new Camera;  // large members: on the heap
    camera->start.channel_name = info->channel_name;
    camera->start.region = info->region;
    camera->start.credentials.access_key_id = info->access_key;
    camera->start.credentials.secret_access_key = info->secret_key;
    camera->start.credentials.session_token = info->session_token;
    camera->start.valid_seconds = info->valid_seconds;
    camera->wire();

    // Real-time video: no modem sleep between packets. RainMaker starts Wi-Fi
    // with the ESP-IDF default, WIFI_PS_MIN_MODEM (the C5 logs "pm start, type: 1"):
    // the radio sleeps between beacons, about 100 ms apart. Measured in the
    // Matter camera at 1080p25 / 4 Mbit/s: the send queue filled ("No buffer
    // space available" by the hundred) and the RTT went from 40 to 750 ms.
    // A mains-powered camera has no reason to sleep.
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Wi-Fi power save off: %s", esp_err_to_name(ps));

    // Both stacks in internal RAM: TLS (RSA verification) and DTLS run deep,
    // and a PSRAM stack must never meet a flash write. The streamer first: the
    // signaling part posts to it as soon as the control plane answers.
    //   core 1: the streamer alone (the media path is the bottleneck: Step 39b)
    //   core 0: signaling, beside Wi-Fi, lwIP and RainMaker (no recorder here)
    if (xTaskCreatePinnedToCore(media_task, "corertc", 16384, camera, 5, nullptr, kMediaCore) != pdPASS ||
        xTaskCreatePinnedToCore(signaling_task, "corertc_sig", 16384, camera, 5, nullptr, kSignalingCore) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the corertc tasks");
    }
    xTaskCreatePinnedToCore(report_task, "corertc_report", 4096, nullptr, 1, nullptr, 0);
}
