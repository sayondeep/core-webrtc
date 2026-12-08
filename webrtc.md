# WebRTC From Scratch — C++, Matter Camera Focus

**Goal:** Learn WebRTC end to end by building every layer from raw sockets, in a way that
runs on **ESP32-P4** and plugs into **Matter's WebRTC camera clusters**.

```
  Matter controller (phone / matterjs-camera-viewer)          Chrome test page
        │ Matter commands (ProvideOffer, Answer, …)                 │ JSON over WebSocket
        ▼                                                           ▼
  ┌─ Matter adapter (ESP only) ─┐                     ┌─ WebSocket test harness ──────┐
  └──────────────┬──────────────┘                     └───────────────┬───────────────┘
                 └──────────────────────┬─────────────────────────────┘
                     generic PeerConnection API (standard WebRTC names)
  ┌───────────────────── GENERIC WEBRTC STACK (C++, src/) ──────────────────┐
  │ SDP → ICE (STUN/TURN client) → DTLS → SRTP → RTP/RTCP                    │
  │                      H.264 + Opus ← MediaSource (file / camera / mic)    │
  └───────────────────────────────────────────────────────────────────────────┘
        ▲ media (UDP, direct or via TURN relay) to the viewer
```

---

## Ground rules

| Rule | Detail |
|---|---|
| Language | C++17, CMake on desktop; same sources build as an ESP-IDF component later |
| Libraries | **None**, except **mbedTLS** (DTLS + AES) — ships in ESP-IDF with HW crypto |
| ESP32-portable | No exceptions, no RTTI (ESP-IDF defaults); platform layer for sockets / time / random; BSD sockets only (lwIP) |
| Checked on the P4 | Every step that can run on the board is **run** there, not only compiled: `esp32/unit_tests` runs all unit tests on the P4; `esp32/peer` runs the current peer against Chrome on the LAN (see `esp32/README.md`) |
| Layering | The stack is a **generic WebRTC stack** with a standard PeerConnection-style API (`create_offer`, `set_remote_description`, `add_ice_candidate`, …). It never includes Matter or ESP-IDF headers. Matter is an **adapter** in the ESP application layer; a WebSocket **test harness** plays the same role on the desktop, and on the P4 until the Matter adapter exists (Steps 36–47) |
| Matter-centric | Means the generic stack has every **capability** a Matter camera needs (both offer/answer roles, trickle ICE, ICE servers per session, several sessions, `m=` line per stream with `a=rid`, RFC 7728, close reasons) — not that it uses Matter's names |
| Test peer | Chrome (desktop), then Matter controller |
| Tools | Wireshark, `ffmpeg`/`ffplay`, `chrome://webrtc-internals`, lldb |
| References (read, never link) | **KVS WebRTC C SDK** (`~/esp/esp-port-for-amazon-kvs-sdk`, used by esp-matter camera), libdatachannel, Pion |
| Matter refs | **Spec:** `~/chip/connectedhomeip-spec/src/app_clusters/` — `webrtc.adoc`, `WebRTC_Provider.adoc`, `WebRTC_Requestor.adoc`, `CameraAVStreamManagement.adoc`, `PushAVStreamTransport.adoc`; `src/device_types/Camera.adoc`. **Code:** `~/esp/esp-matter/examples/camera` |

### Who writes what
- **Claude:** writes the code — one small, runnable step at a time, heavily commented with RFC references.
- **You:** read it, run it, watch it on the wire, break it, ask questions.

### Loop for every step
1. Read the code alongside the RFC section it cites.
2. **Predict** what you'll see before running.
3. Run it; verify against the real thing (Wireshark / Chrome / ESP32).
4. **Break it on purpose** — predict the failure, confirm.
5. Commit → learning entry added to the *Log*.

### Build & run (desktop)
```bash
cmake -B build && cmake --build build -j
```

**CI** (`.github/workflows/ci.yml`, every push): desktop build + unit tests on macOS and Linux · the same tests under ASan + UBSan · a build of every ESP32-P4 app with ESP-IDF 6.2. CI cannot run on the board: the on-device run of each step stays manual.

---

## What the Matter spec requires of a camera  *(from `webrtc.adoc`, `Camera.adoc`, `CameraAVStreamManagement.adoc`)*

| Requirement | Spec says | Where in plan |
|---|---|---|
| Full WebRTC | Implement **all IETF required elements of RFC 8825** and its dependent RFCs, at least as a "WebRTC Non-Browser" | All of Track A **and** Track B |
| Roles | Camera = **Provider** server + **Requestor** client (mandatory); the reverse roles optional | 12, 39 |
| Signaling flows | **Normal**: controller `ProvideOffer` → camera answers via `Answer` · **Standby**: `SolicitOffer` → camera sends `Offer` (DeferredOffer, ≤ 30 s) · **Camera-initiated** (camera as Requestor) · trickle ICE both ways · `EndSession`/`End` with **EndReason** | 12, 39 |
| Offer *and* answer | Camera must generate both | 14 |
| Multi-stream | Each Matter audio/video stream = its **own `m=` line with unique SSRC** | 14, 49 |
| RFC 8851 `a=rid` | Every video `m=` line carries `max-width`, `max-height`, `max-fps`, `max-br` | 14, 49 |
| RFC 7728 pause/resume | RTCP PAUSE / RESUME / UNPAUSE / REFUSED per SSRC; `a=inactive` = start paused | 49 |
| ICE servers | `ICEServers` (`stun:`/`stuns:`/`turn:`/`turns:` + TLS root via **CAID**) and `ICETransportPolicy` arrive in the command | 15, 48, 51, B4 |
| In-home vs out-of-home | In-home: no STUN/TURN, host candidates, signaling over CASE · Out-of-home: STUN/TURN | 41, 51 |
| Codecs | Video **H.264 mandatory**; HEVC, VVC, AV1 optional · Audio **Opus mandatory**; AAC-LC optional | 27–37, 42 · B7 |
| Metadata feature (optional) | DataChannel with protocol `urn:csa:matter:av-metadata` | B3 |
| Provisional (in progress) | SFrame end-to-end encryption (RFC 9605), RFC 9626 key-frame marking, `UpdateSession` | C2 |
| Push AV (optional cluster) | CMAF ingest over HTTPS/HTTP-2 with TLS client certs | C1 |
| Shared streams | A video/audio stream has a **ReferenceCount** = number of users (WebRTC sessions, push transports) sharing it; `KeyFrameInterval` 4000 ms recommended with push transports; `MaxEncodedPixelRate` and `MaxConcurrentEncoders` describe the encoder budget | 30, 38, 40, C1 |

## ESP32-P4 media pipeline facts  *(researched 2026-11-28 from Espressif docs; drives Steps 23–37 and 45)*

Sources: `esp_h264` 1.5.1 readme + changelog, "esp h264 use tips" blog, `esp_video` 2.5.0 docs,
ESP-WebRTC solution docs, `esp_peer` 1.5.8 readme, `esp_capture` example, KVS port blog.
✅ = documented · ❓ = not documented, verify in the camera experiment (Step 35) · 🔬 = measured in Step 35 (`esp32/camera_lab`, esp_h264 1.4.1, esp_video 2.6.0, SC2336, P4 v3.2).

| Topic | Fact | Design consequence | Step |
|---|---|---|---|
| Capture | `esp_video`, V4L2-style: `/dev/video0` = MIPI-CSI, `/dev/video20` = ISP stats. ISP turns RAW8/RAW10 into RGB/YUV420/YUV422. `REQBUFS`/`QBUF`/`DQBUF`, MMAP or USERPTR, typically 3 buffers ✅ | Capture is a **blocking loop in its own task** → the event loop needs a thread-safe `post()` + wakeup | 30, 37 |
| Sensor | SC2336 (the verified one): RAW10 1280×720@30 and 1920×1080@30 ✅. 🔬 Found on the P4 + C5 core board with the default pins (SCCB SCL 8 / SDA 7, no reset/power-down pin), PID 0xcb3a; 1080p frames every 33.3 ms (30.01 fps). The capture buffer's `timestamp` and `sequence` are **always 0**. Auto exposure works (a lit room is exposed correctly); the picture has a **green tint** (white balance, not looked into yet) | Stamp frames ourselves at `DQBUF` (Step 30a's sources already do); camera drops are only visible as gaps in our own clock | 37, 40 |
| Encoder | `esp_h264` hardware encoder, **Baseline profile**, level chosen from Annex A limits; ≤1080p30; width 80–1920, height 80–2032 (docs disagree: 2048) ✅. 🔬 SPS: profile_idc 66 with constraint_set0+1 (**Constrained Baseline**), level **4.1 at 1080p** (`42c029`), 3.0 at 640×480 (`42c01e`); CAVLC, POC type 2, 1 reference frame, frame_num 8 bits, VUI with 30 fps timing | Our SDP says `42e01f` (level 3.1, too low for 1080p): Step 37 must announce the level the SPS really carries (`42e029`/`42c029`) | 14, 27, 35, 37 |
| Encoder budget | Documented performance is **one 1080p30 stream** (≈ 62 Mpixel/s); fps scales down with total pixels ✅. 🔬 Alone: 1080p **33.6 ms** per frame (61.6 Mpixel/s: exactly 30 fps, no headroom), 720p 15.3 ms, 640×480 5.7 ms; CPU ~3 % (the encode is hardware; process() waits). **With the camera running: 36.8–37.5 ms → 26.9 fps** — the same synthetic picture is 11 % slower while the ISP writes into PSRAM: shared memory bandwidth, not content | Live **1080p30 is not reachable** with camera + encoder (~27 fps): Step 37 uses 1080p25 (the sensor has RAW10 1080p25 modes) or 720p30, and measures again with Wi-Fi + SRTP running. Stream and record **share one encode** | 30, 37, 38, C1 |
| Encoder input | YUV420 (`O_UYY_E_VYY`), also UYVY/VUY/BGR888/RGB565 on chip rev ≥ 3.0 (ours is v3.2) ✅. Buffers must be **DMA-reachable and cache-line aligned** (64 B internal, 128 B PSRAM) ✅ | Camera → ISP (YUV420) → encoder; our code never touches raw frames | 37 |
| Encoder output | One buffer per frame, with `frame_type` (IDR/I/P), `pts`, `dts` ✅. **SPS + PPS on every IDR** ✅. 🔬 Annex B with **4-byte start codes** everywhere; **one slice per frame**; NAL types 1, 5, 7, 8 only (no AUD, no SEI). Largest NAL unit ~100 kB (synthetic) to 209 kB (the camera's first IDR) = 86–178 FU-A pieces. Keyframe : P-frame ≈ 5.6–6.5 on detailed content at 4 Mbit/s, ≈ 1.1 on the dark, noisy camera scene | `MediaSource` delivers whole frames + type + timestamp; **FU-A is the main path**; size the packet history and pacer for ~180-packet keyframes | 27, 30, 34 |
| Keyframe on demand | `esp_h264_enc_force_idr()` since **1.3.7**: next frame is IDR, GOP unchanged, non-blocking, thread-safe ✅. 🔬 The **very next frame** is an IDR (also from the camera), but the GOP is **not** unchanged: it **restarts** from the forced IDR (IDRs at 30, 45, 75 instead of 30, 45, 60). esp_video 2.6.0 pins esp_h264 **1.4.***, which has it. The `/dev/video11` V4L2 encoder exposes only I-period, bitrate, min/max QP — **no force-key-frame control** ✅ | PLI → `MediaSource::request_keyframe()` → `force_idr()`. Use `esp_h264` directly (≥ 1.5.1), not the V4L2 M2M node. esp-matter's camera example pins 1.0.4, which lacks it | 33, 37 |
| Rate control | `bitrate`, `qp_min`, `qp_max`; `set_bitrate` / `set_fps` / `set_gop` at **runtime** ✅. `set_fps` regenerates SPS/PPS ✅. 🔬 `set_bitrate` 4 → 1 Mbit/s: frame sizes drop on the **next frame**; per half second 2.3, 1.1, 1.9, 1.3 Mbit/s (it hovers ~1.6× high); back to 4: ~1 s to climb. SPS/PPS **unchanged**. Rate control swings widely per frame (QP 27–45 on the camera, with `qp_min` 10 / `qp_max` 45): visible as quality **pulsing** within a GOP (sharp, then blurry; P-frames down to 191 bytes) — try a narrower QP range in Step 37 Blog's ladder: < 1 Mbps → 800 k/15 fps, < 3 Mbps → 2 M/25 fps, else 4 M/30 fps | BWE → `MediaSource::set_bitrate()`; packetizer must accept new SPS/PPS mid-stream | 29, 37, B1 |
| Overflow | Coded frame larger than the output buffer → `ESP_H264_ERR_OVERFLOW`, encoder **forces the next frame to IDR** ✅. 🔬 With a buffer too small for any IDR (20 kB at 1080p) it **never recovers**: every frame fails, every frame is an IDR again (`-1`/fail, logged "out buffer is too small") | Size the output buffer for the worst-case IDR (a raw frame, w×h×1.5, is always enough); treat an overflow as "frame lost, keyframe coming" | 37 |
| Dual stream | Two streams from one source (documented example: 1080p + 480p); **same GOP (and fps) for both** ✅. 🔬 1080p + 640×480: **39.2 ms per pair → 25.5 fps** (alone 33.6 + 5.7 ms: the pixels add up); both streams valid (`42c029` / `42c01e`) | Fits Matter multi-stream (`m=` line per stream); `MaxConcurrentEncoders` = 2; two streams cost the 1080p stream its 30 fps | 35, 40, 49 |
| Timestamps | Encoder passes through the `pts` we give it ✅; 🔬 `v4l2_buffer.timestamp` is **0** (and `sequence` too): no capture clock from the driver | Stamp frames at `DQBUF` with `platform::now_ms()` (monotonic); RTP timestamp and A/V sync derive from that capture time | 31, 44 |
| Memory | Hardware encoder ≈ 140 KB at 1080p ✅. 🔬 Large blocks are the real constraint: 3 capture buffers of 3.1 MB, the encoder's own buffers, recordings. Opened after other large allocations, the encoder failed ("No memory for parameter handle") with 26 MB of PSRAM free but fragmented; allocate camera + encoder buffers **at start-up** and keep them. `esp_peer` (Espressif's own stack) ≈ 60 KB per connection; its defaults: send pool 400 KB, video jitter cache 400 KB, 3 resends ✅ | Targets for the Step 52 comparison; first sizing for our retransmission buffer | 34, 52 |
| DTLS on IDF | `CONFIG_MBEDTLS_SSL_PROTO_DTLS`, `CONFIG_MBEDTLS_SSL_DTLS_SRTP`; on IDF 6 also `CONFIG_MBEDTLS_X509_CREATE_C` ✅ | Add to the board/app defaults when DTLS arrives | 19–21, 36 |
| Flash encryption | Encoder buffers in PSRAM must come from the unencrypted region (`CONFIG_SPIRAM_ENC_EXEMPT`) ✅ | Product-hardening note | 37 |

**Design decisions taken from this**
1. `MediaSource` = frames {data, size, frame type, capture time} + `request_keyframe()` + `set_bitrate()`. File, own-encoder and camera sources behave identically (Step 30).
2. **Frame bus**: one encoded frame, reference-counted, delivered to any number of sinks — WebRTC sessions now; the recording muxer and pre-roll buffer later. Nothing downstream may modify the frame (Step 30).
3. **Encrypt while copying**: each viewer has its own SRTP key, so in-place encryption of a shared frame is impossible. The sender reads from the frame buffer and writes ciphertext straight into that viewer's packet buffer — one pass, no intermediate copy (Step 30).
4. `EventLoop::post()` (thread-safe, wakes `poll()`): capture/encode task → network loop (Step 30).
5. Camera experiment (Step 35, no WebRTC): capture → encode → `.h264` → analyzer. Answers the ❓ rows.

### Target: live stream **and** recording, both 1080p30, at the same time

**Possible — with one shared 1080p30 encode, not two.** Matter models exactly this: a stream's
`ReferenceCount` counts every WebRTC session and push transport using it.

```
camera → ISP → H.264 encoder (1080p30, one stream)
                     │  frame bus (ref-counted frames)
     ┌───────────────┼──────────────────────┬─────────────────────┐
 WebRTC viewer 1   WebRTC viewer N     pre-roll ring (PSRAM)   CMAF muxer → HTTP/2 + TLS upload
 (RTP + SRTP, UDP, lossy, low delay)   (last N seconds)        (fMP4 segments, TCP, reliable)
```

| Consequence of sharing | What we do |
|---|---|
| One bitrate for both. A weak live link cannot lower its own bitrate without lowering the recording's | Recording has priority (Matter `StreamUsagePriorities`): the shared stream keeps its configured bitrate; a struggling viewer gets NACK/RTX/FEC, then frame-dropping to the next IDR. Optional fallback: a second low-resolution stream for live via the dual encoder ❓ |
| A viewer's PLI forces an IDR that also lands in the recording | Legal in CMAF (extra keyframes inside a segment are fine), only costs bytes. Rate-limit forced IDRs (≤ 1 per second) |
| Recording wants a regular keyframe (spec recommends every 4000 ms); a viewer joining mid-GOP would wait up to 4 s | Force one IDR when a viewer joins |
| Pre-roll must be ≥ the keyframe interval; spec recommends ≥ 2 × segment duration | Ring of encoded frames in PSRAM: 8 s at 4 Mbit/s ≈ 4 MB. The encoder must already be running before the trigger |
| WebRTC is lossy and real-time, upload is reliable TCP | Separate queues per sink; a stalled upload buffers in PSRAM and never blocks the live path |
| fMP4 wants length-prefixed NAL units, RTP wants raw NAL units, the encoder emits a byte stream | Parse NAL boundaries once per frame (Step 27 code); each sink formats from the same boundaries |
| Uplink: ~4 Mbit/s live + ~4 Mbit/s upload through the C6 over SDIO; SRTP + TLS encryption for both ❓ | Measure throughput and CPU in Step 37; hardware AES for both |

**Espressif stacks, for comparison:** `esp_peer` (libpeer-based: ICE, DTLS via mbedTLS, SRTP via libSRTP, SCTP, NACK + jitter buffer; no documented bandwidth estimation, FEC or PLI hooks) · KVS port (used by the esp-matter camera; split mode with signaling on C6/C5 and streaming on P4).

## Structure

- **Track A — Core:** the shortest path to a working **Matter camera on ESP32-P4**, built entirely from scratch.
- **Track B — Required plug-ins, done after Track A:** every remaining WebRTC concept. *Later, never skipped.*
  The plan is not finished until every box in Track B is ticked.

The core exposes interfaces so every Track B module plugs in without rewriting the core,
on desktop and ESP32 alike:

| Interface | Core implementation | Track B plug-ins |
|---|---|---|
| `platform::` (socket, time, random, log) | POSIX (macOS), ESP-IDF / lwIP | — |
| `Signaling` interface (offer, answer, candidate, ICE servers, request-offer, bye, ready) | WebSocket harness (desktop + P4 tests), Matter adapter (ESP), **bridge** | WHIP or other signaling |
| `PeerConnection` interface (generic, standard WebRTC names) | the stack itself, **bridge** | — |
| `Link` under the bridge: framed bytes, nothing more | in-process, local socket | SDIO (P4 ↔ C6), UART / SPI (Linux ↔ ESP32) |
| `MediaSource` / `MediaSink` | `.h264`/`.opus` files, P4 camera + encoder, mic/speaker | — |
| `Packetizer` / `Depacketizer` | H.264, Opus | VP8, HEVC, G.711 |
| Candidate gatherers | host, srflx, relay (UDP) | mDNS, TURN-TCP/TLS, ICE-TCP |
| RTP sender/receiver add-ons | NACK retransmit buffer, PLI, audio jitter buffer | header ext, TWCC/GCC/REMB, RTX, FEC, video receive |
| Session add-ons | N viewers, ICE restart | SCTP DataChannel, renegotiation, stats, SRTP-GCM, SFU |

### Together or split  *(decided 2026-12-01)*

Signaling and streaming are two parts that never call each other directly. Each sees only
"send this message" / "a message arrived". The same code gives both flavours:

```
  TOGETHER (one program, one chip)             SPLIT (two programs, or two chips)

  ┌ signaling ┐   in-process   ┌ streamer ┐    ┌ signaling ┐          ┌ streamer ┐
  │ WebSocket │◄──────────────►│ ICE DTLS │    │ + bridge  │◄══ link ═►│ + bridge │
  │ / Matter  │    messages    │ SRTP RTP │    └───────────┘  framed   └──────────┘
  └───────────┘                └──────────┘      C6 / ESP32    bytes    P4 / Linux
```

- **Shape** (as in Espressif's KVS port): a `Signaling` interface and a `PeerConnection` interface; a **bridge** implements each one by forwarding messages, so neither real part knows whether its partner is local or remote.
- **Link** (our addition): the bridge sits on a separate layer that only moves framed bytes — in-process, a local socket (two terminals on the Mac), SDIO on the P4 + C6, UART/SPI for a Linux board with an ESP32. The link can change without touching the parts, and split mode can be tested without hardware.
- **Rules:** the message encoding is defined byte by byte (two different machines must agree) · the two ends need not share an IP address · a **ready** handshake (the streamer may be asleep when an offer arrives) · large items such as ICE servers with TURN credentials can be paged.
- Split is a property of the **generic** stack, not of Matter: Matter, the WebSocket harness and any cloud signaling are just implementations of `Signaling`.

### Product direction: a Matter companion chip  *(discussed 2026-12-01; nothing here is built yet)*

**Idea:** a small always-on chip (first choice **ESP32-C5**) runs the whole Matter camera stack and the
signaling part. Any camera with a WebRTC stack — ours or someone else's — becomes a Matter camera by wiring
to that chip and implementing the link messages. Our streamer is then one implementation among many, and
**the link protocol is the product**: public, versioned, stack-neutral, never assuming the other end is our code.

```
  Matter controller ◄── Matter (CASE, TCP for large messages) ──► companion chip        camera processor
                                                                  Matter clusters   link  any WebRTC stack
  viewer ◄────────────── ICE / DTLS / SRTP (UDP), direct ─────────────────────────────►  encoder, sensor
```

**Who does what.** Matter only produces decisions; the camera carries them out. Everything that touches
frames stays on the camera; nothing Matter-named crosses the link.

| Matter says | The link carries (generic) |
|---|---|
| ProvideOffer / SolicitOffer / ICE candidates / EndSession | offer, request-offer, candidate, bye (Step 17a messages) |
| ICEServers, ICETransportPolicy of a session | ice-servers (Step 17b) |
| Allocate a video stream: codec, resolution, fps, bitrate range, keyframe interval | stream configuration |
| Read the camera's limits (attributes) | capabilities, sent by the camera when it becomes ready; **cached** on the chip, because Matter may ask while the camera sleeps |
| Session ended / failed | session state, camera → chip (also a session list after a link reconnect) |
| CaptureSnapshot | snapshot request with a **size limit**, image back |
| Push AV: allocate / trigger transport, TLS endpoint | upload settings, certificates, trigger; events back |

The messages mirror the standard WebRTC API on purpose: a vendor's adapter maps them one to one onto its
own stack (ours is `pc/local_streamer.cpp`, ~130 lines).

**How the camera is attached** — one protocol, three links:

| | A. Add-on chip | B. Chip replaces the Wi-Fi module | C. No hardware change |
|---|---|---|---|
| Link | **UART** (TX, RX, RTS, CTS + wake pin + reset pin) | SDIO via esp-hosted (as P4 + C6/C5 today) | LAN: TCP + TLS |
| Camera's network | its own | through our chip; one shared IP | its own |
| Video passes through our chip | no | yes | no |
| Camera-side change | small board change + firmware | redesign: board, Linux Wi-Fi driver, networking, radio approvals | firmware only |
| Wake a sleeping camera | yes (pin) | yes | no |

Decision: **wired by default, UART first** (any manufacturer can evaluate it), SDIO for new designs, the
TCP link for development and retrofits. A wire needs no pairing, no discovery and no encryption, and only
a pin can wake a sleeping processor.

**On top of any wire: a chunking layer** (between bridge and raw link; the TCP link does not need it):
pieces of 1–4 kB tagged with message id, offset, total · CRC-32 per piece and resend (UART/SPI have no
error detection) · two priorities, control before bulk, so a call can start while an image is in transit ·
receiver-granted pacing so a small chip is never flooded.

**Snapshots — decided: fast path over the LAN, keyed by the wire.**
1. Chip → camera over UART: "snapshot #n, at most N bytes, send it to `<chip ip:port>`, one-time key K".
2. Camera connects to that address and sends the JPEG encrypted and authenticated with K.
3. Chip verifies, confirms over UART, hands the image to Matter.
The key never touches the network and is used once; the address is stated in every request, so no pairing
and no discovery are needed (the same idea as the fingerprint in SDP: the trusted channel authenticates the
fast one). If the connection does not come up within ~1 s (guest network, other subnet, Wi-Fi down): the
same image goes over UART in chunks. UART alone: ~2 s for 200 kB at 921600 baud, ~17 s at 115200.

**Push AV in the split** — UART is enough; no bulk data crosses the link.
- The **camera** records and uploads: encoder, pre-roll ring, CMAF packaging, HTTP/2 + TLS (track C1).
  The chip passes the URL, root certificate, segment settings, triggers and the time of day; the camera
  reports began / ended / failed and motion-in-zone.
- The upload's private key is created **on the camera**: Matter's `TLSClientCSR` is answered with a signing
  request made there and `ProvisionClientCertificate` is passed through. A private key never crosses the link.
- **Sleep conflict:** pre-roll and motion detection from the picture need the camera running. Either the
  camera stays on (full Push AV, no power saving), or a low-power sensor on the chip triggers it (big
  saving, the first second or two is lost). A product decision; same messages either way.

**Wireless link (option C), when it is used:** join the same LAN → the chip advertises a name (mDNS), the
camera looks it up → pair once with a code (shared secret, like Matter's own commissioning) → the camera
connects out, TCP + TLS authenticated with that secret → version, ready, capabilities, ICE servers →
heartbeat every few seconds, reconnect and re-discover on silence. Keep it open all the time (the camera
must be reachable anyway). Costs that are not traffic: the camera must stay on Wi-Fi, and it cannot be
woken from deep sleep this way. Of these stages only connect / retry / ready exist (Step 17b).

**Chip choice.** ESP32-C5: PSRAM (snapshots and Matter headroom), Wi-Fi 6 power saving for always-on,
5 GHz when it is also the camera's radio, SDIO slave, Bluetooth for commissioning. ESP32-C6: proven here,
no PSRAM (snapshot size is the limit). ESP32-S3: only when the camera has its own network (no SDIO slave,
Wi-Fi 4). To measure before choosing: free RAM with the full camera cluster set after commissioning.

**Requirements Matter puts on the camera's stack:** H.264 and **Opus** (many IP cameras send G.711/AAC),
ICE servers per session, offers in both directions, stream settings on request, snapshots; CMAF upload
if Push AV is wanted.

**Related findings**
- A plain RTSP camera could be served by adding a streamer that takes RTSP as its video source: RTSP's
  H.264 RTP payload is the same as WebRTC's, so no re-encoding — rewrite headers, encrypt as SRTP. Audio
  needs converting to Opus; keyframes on request only via ONVIF. Whether that streamer fits on a C5
  together with Matter is unmeasured.
- An SFU only fits Matter as a **controller** (an ecosystem hub, or any third-party Camera Controller the
  user adds). Then the camera carries one session per ecosystem, not per viewer. No neutral SFU can sit
  between ecosystems, so the camera still needs a few sessions of its own (Step 38).
- The P4 has no hardware H.264 decoder: video playback on the P4 is out of scope.

**Open questions (not answered by reading code):** how much a pre-certified chip shortens Matter
certification for a camera maker (ESP ZeroCode is the precedent to study) · privacy modes: the chip can only
ask the camera to stop · the largest snapshot Matter carries and how long it waits · which clusters are
mandatory for the camera device type · whether a camera may be presented through a separate box (bridging).

### Where code lives

```
src/                      generic WebRTC stack — portable C++, no Matter, no ESP-IDF
  platform/               the only OS-specific code (POSIX / ESP-IDF)
  pc/                     Signaling + PeerConnection interfaces, messages, bridge        (Steps 17a–17b)
  link/                   links under the bridge: in-process, local socket               (Step 17b)
  harness/                WebSocket signaling part for tests (desktop, and the P4 until Step 39)
  mp4/ hls/ dash/ http2/    the CMAF recorder (library cmaf_recorder) — no WebRTC, no Matter (track C1)
examples/matter_push_av/  Matter's Push AV upload rules, as a user of the recorder           (C1.15)
apps/  web/  tests/       desktop programs, WebSocket harness, test pages, unit tests
esp32/
  boards/                 board configs (P4 + C6 core board)
  components/wr/          src/ built as an ESP-IDF component
  components/wr_media/    ESP-specific media: camera + hardware encoder, mic, speaker   (Steps 35–37, 45)
  components/wr_matter/   Matter adapter: cluster delegates → generic PeerConnection API (Step 39)
  matter_camera/          the camera application                                         (Steps 39–41, 51)
```

Dependencies point one way: the adapter knows Matter and the stack; the stack knows neither Matter nor ESP-IDF.

---

# Track A — Core: Matter camera on ESP32

## A1 — STUN  *(the camera's first question: "what is my address?")*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **1** ✅ | UDP echo client/server, `poll()` event loop | `man poll` | Ping/pong with RTT |
| **2** ✅ | Raw STUN Binding Request, hex-dump reply | RFC 8489 §5–6 | Reply bytes visible |
| **3** ✅ | Parse reply → public IP (XOR-MAPPED-ADDRESS) | RFC 8489 §14.2 | Public address printed |
| **4** ✅ | Own STUN server | RFC 8489 §6.3 | Probe ↔ own server |
| **5** ✅ | Chrome uses own STUN server | — | `srflx` from own server in webrtc-internals |
| **6** ✅ | FINGERPRINT (`crc32`) | RFC 8489 §14.7 | Wireshark: fingerprint correct |
| **7** ✅ | MESSAGE-INTEGRITY (`sha1`, `hmac_sha1`) | RFC 8489 §14.5, RFC 5769 | RFC 5769 vectors pass |

## A2 — Portability + first ESP32 run

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **8** ✅ | Remove exceptions, add `platform/` (socket, time, random, log) | ESP-IDF C++ support docs | Builds with `-fno-exceptions -fno-rtti` |
| **9** ✅ | 🎯 `stun_probe` as an ESP-IDF app over Wi-Fi | ESP-IDF Wi-Fi station example | ESP32 prints its public IP |

## A3 — Signaling  *(generic; the test harness — desktop, and the P4 until Step 39)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **10** ✅ | TCP socket + minimal HTTP server | RFC 9112 (skim) | Browser loads page from your server |
| **11** ✅ | WebSocket (handshake via SHA-1 + base64, framing, masking) | RFC 6455 §4–5 | Browser `ws.send()` echoes |
| **12** ✅ | Generic signaling: JSON messages `offer`, `answer`, `candidate`, `bye` (+ `request-offer`) relayed between peers in a room, matching the browser's own objects one to one; exercises the three flows a camera needs (viewer offers · camera offers on request · camera initiates) | RFC 8829 §3 (JSEP overview), spec `webrtc.adoc` §Signaling Flows | Two browser tabs call each other through your server, in both offer directions |

## A4 — ICE, the full agent

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **13** ✅ | SDP parser | RFC 8866 §5 | Chrome's offer → structs |
| **14** ✅ | SDP generator: offer **and** answer, BUNDLE, rtcp-mux, `a=setup:actpass/active/passive`, one `m=` line per stream, `a=rid` with `max-width/height/fps/br` | RFC 8829 §5.2–5.3, RFC 8843, RFC 8842, RFC 8851 | Chrome accepts your SDP |
| **15** ✅ | Candidate gathering: host + srflx (ICE servers + transport policy given per session), trickled via signaling | RFC 8445 §5.1, RFC 8838 | Chrome receives candidates one by one |
| **16** ✅ | Connectivity checks: USERNAME, PRIORITY, ICE-CONTROLLING/CONTROLLED, role conflict, pacing | RFC 8445 §6–7 | Checks succeed both ways |
| **17** ✅ | Nomination + consent freshness | RFC 8445 §8, RFC 7675 | 🎉 webrtc-internals: **ICE connected** |

## A4b — Together or split  *(before DTLS, while the glue in `apps/peer.cpp` is still small)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **17a** ✅ | `Signaling` and `PeerConnection` interfaces + typed messages in `src/pc/`; the ICE/SDP logic moves out of `apps/peer.cpp` into the stack; `peer` becomes pure wiring (WebSocket signaling ↔ peer connection, in-process) | KVS port `app_webrtc_if.h` (for the shape), RFC 8829 §3–4 | Same result as Step 17 on the Mac and the P4, with no ICE or SDP code left in the app |
| **17b** ✅ | Bridge implementations of both interfaces + `Link` layer: framing, byte-defined message encoding, ready handshake; links: in-process and local TCP socket; programs `signaling` and `streamer` | KVS port `signaling_serializer.h`, `docs/ice_server_bridge.md` | Two terminals on the Mac: Chrome reaches ICE connected with signaling and streamer in separate processes; "together" still works on the P4 |

Split on real hardware (SDIO link P4 ↔ C6, wake from deep sleep, other wires) is **B7**: it needs firmware on the C6 too.

## A5 — Security

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **18** ✅ | Demux STUN / DTLS / RTP / RTCP on one port | RFC 7983 §7 | Packets routed correctly |
| **19** ✅ | Self-signed **ECDSA P-256** cert + SHA-256 fingerprint (mbedTLS) | RFC 8122 §5 | Fingerprint matches cert |
| **20** ✅ | DTLS client **and** server over your socket: flights, retransmission, cookie, fingerprint check | RFC 6347, RFC 8842 | 🎉 **DTLS connected** |
| **21** ✅ | DTLS-SRTP: `use_srtp`, key export | RFC 5764 §4 | Keys match on both sides |
| **22** ✅ | **SRTP/SRTCP by hand**: KDF, AES-128-CM, HMAC-SHA1-80, ROC, replay protection | RFC 3711 §3–4, App. B | RFC test vectors pass |

## A6 — Video encoding, learned by doing  *(what the camera's encoder actually does)*

| # | Build | What you learn | ✅ Done when |
|---|---|---|---|
| **23** ✅ | Raw video by hand: a moving test pattern as **YUV 4:2:0** frames in a `.yuv` file | Pixels, RGB ↔ YUV, chroma subsampling, planar vs packed layouts (the P4 encoder's `O_UYY_E_VYY`), raw bitrate maths (1080p30 ≈ 746 Mbit/s → why we compress ~200:1) | `ffplay` shows your pattern |
| **24** ✅ | Spatial compression on one frame: 4×4 integer transform + quantisation + inverse | Why smooth areas compress well, what **QP** does, blockiness, PSNR; "an I-frame is basically a JPEG" | Picture rebuilt at QP 20 / 30 / 40, with size estimate and PSNR |
| **25** ✅ | Temporal compression: block-matching motion search between two frames, vectors + residual | **I / P / B frames**, motion vectors, GOP, why an **IDR** resets everything, why one lost packet corrupts the picture until the next keyframe (→ NACK, PLI) | Frame 2 rebuilt from frame 1; "drop a block" shows error spreading |
| **26** ✅ | Bit reader + **Exp-Golomb** (`ue(v)`, `se(v)`) | How H.264 packs syntax into bits; CAVLC vs CABAC (Baseline = CAVLC only) | Unit tests against the spec's Exp-Golomb table |
| **27** ✅ | **H.264 analyzer**: Annex-B start codes, NAL header, emulation-prevention bytes, access units; parse **SPS / PPS / slice header** | NAL types (SPS 7, PPS 8, IDR 5, slice 1, SEI 6), `profile_idc` / `level_idc`, resolution and cropping; where SDP's `profile-level-id` comes from | Prints profile, level, resolution and a per-frame table (type, size) for any `.h264` file |
| **28** ✅ | **Your own H.264 encoder**, the smallest valid one: SPS + PPS + **I_PCM** macroblocks | An encoder only has to emit a legal bitstream; macroblocks, slices, what each header is for. Becomes a test video source | `ffplay` plays the file your encoder wrote |
| **29** ✅ | Encoder lab: one clip through `ffmpeg` at different bitrate / GOP / QP / profile / slice settings, charted with the Step 27 analyzer | Rate control (CBR, VBR, CQP), **keyframe size spikes** (→ pacing), GOP length vs latency vs join time, Baseline vs Main vs High, why real-time avoids B-frames (`pts` ≠ `dts`), MTU-sized slices vs FU-A | Table: settings → average bitrate, largest frame, packets per frame; chosen 1080p30 settings |

Read: H.264 spec (ITU-T H.264) §7.3–7.4, §9.1, Annex A, Annex B · RFC 6184 §1.3.

## A7 — Video send

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **30a** ✅ | `MediaSource` + **frame bus** (ref-counted frames → N sinks), `EventLoop::post()`; file source, our encoder in its own thread | — | Sinks join and leave, the source runs while anyone watches; a stream with dropped pictures still decodes |
| **30b** ✅ | RTP + H.264 packetizer: single NAL, **FU-A**, **STAP-A**; encrypt-while-copying into packet buffers | RFC 3550 §5, RFC 6184 §5–6 | Wireshark decodes H.264 from a file and from your Step 28 encoder |
| **31** ✅ | 90 kHz timestamps from capture time, marker bit, **pacing** | RFC 3550 §5.1 | 🎉 **Chrome plays video from your peer** |
| **32** ✅ | RTCP: SR, RR, SDES, compound; RTT | RFC 3550 §6 | RTT shown |
| **33** ✅ | PLI/FIR → `request_keyframe()` (rate-limited) | RFC 4585 §6.3, RFC 5104 | Late joiner gets picture fast |
| **34** ✅ | NACK → retransmission buffer | RFC 4585 §6.2 | Clean video under loss |

## A8 — ESP32-P4 camera  *(hardware early, so its limits shape everything after)*

| # | Build | ✅ Done when |
|---|---|---|
| **35** ✅ | Camera experiment, no WebRTC: `esp_video` capture → `esp_h264` hardware encoder (1080p30) → `.h264` → Step 27 analyzer. Try `force_idr`, runtime bitrate, dual stream | The ❓ rows in "P4 media pipeline facts" are answered |
| **36** ✅ | The stack on the P4: ICE + DTLS (mbedTLS, hardware crypto) + SRTP as an ESP-IDF component, streaming a **file** from flash | File stream from the P4 plays in Chrome |
| **37** ✅ | `CameraSource`: capture task → encoder → frame bus → loop; PLI → `force_idr()`; PSRAM buffers; measure throughput, CPU and latency at 1080p30 | 🎉 **Live 1080p30 camera in Chrome** |

## A9 — Several viewers  *(moved before TURN, 2026-12-06: a home camera serves the family before it serves a phone on cellular)*

| # | Build | ✅ Done when |
|---|---|---|
| **38** ✅ | Multiple viewers on one shared stream: frame bus → N sessions, per-session SRTP, stream reference count, IDR on join | 3 viewers of the 1080p30 camera at once |

## A10 — Matter, in the home  *(moved before TURN, 2026-12-06: in-home Matter needs no STUN/TURN — host candidates only)*

| # | Build | ✅ Done when |
|---|---|---|
| **39** ✅ | **Matter adapter** (`esp32/components/wr_matter`, outside the stack): WebRTC Transport **Provider** server + **Requestor** client delegates translate commands to the generic API — `ProvideOffer` → `set_remote_description` + `create_answer` → `Answer`; `SolicitOffer` → `create_offer` → `Offer`, then `ProvideAnswer`; `ProvideICECandidates`/`ICECandidates` ↔ `add_ice_candidate`/`on_ice_candidate`; `EndSession`/`End` ↔ `close(reason)`. Session-ID table, CurrentSessions, EndReason mapping live here | Offer/answer via Matter commands |
| **40** ✅ | End-to-end with `matterjs-camera-viewer`, **in-home** (host candidates, no STUN/TURN) | 🎉 **Your stack, a Matter camera** (in the home) |
| **41** | **Camera AV Stream Management** *(moved after the in-home milestone, 2026-12-07)*: stream allocation → encoder config, stream IDs ↔ `m=` lines, `ReferenceCount`, `MaxConcurrentEncoders`, `MaxEncodedPixelRate` | Controller allocates the 1080p30 stream |

## A11 — Audio, both ways  *(moved after Matter in the home, 2026-12-07: a video-only Matter camera first, audio added to it)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **42** | Opus send (pre-encoded file), 48 kHz clock | RFC 7587 | Chrome plays audio |
| **43** | Talk-back: receive Opus, audio jitter buffer | RFC 7587, RFC 3550 App. A.8 | Browser mic → file |
| **44** | A/V sync: RTP ↔ NTP in SR | RFC 3550 §6.4.1 | Lips match |
| **45** | P4 microphone and speaker (Opus), FreeRTOS task split, Wi-Fi power save off | — | Two-way audio with the live camera, stable latency |

## A12 — TURN  *(viewer on cellular, camera at home)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **46** | TURN server: Allocate + long-term auth (`md5`), Refresh | RFC 8656 §5–7, RFC 8489 §9.2 | Chrome gets `relay` candidates |
| **47** | Permissions, Send/Data, ChannelBind/ChannelData | RFC 8656 §9–12 | Two browsers call through YOUR relay |
| **48** | TURN **client** in your ICE agent | RFC 8656 | 🎉 Your peer ↔ Chrome, relay only |

## A13 — Camera sessions

| # | Build | ✅ Done when |
|---|---|---|
| **49** | Multi-stream: several video/audio streams per session (own `m=`/SSRC, `a=rid`), dual encoder, **RFC 7728 pause/resume**, `a=inactive` start | Viewer pauses/resumes a stream without renegotiation |
| **50** | ICE restart (network change), teardown (`EndSession`/`End` + EndReason) | Survives Wi-Fi reconnect |

## A14 — Matter, out of home

| # | Build | ✅ Done when |
|---|---|---|
| **51** | Matter **out-of-home**: ICEServers and ICETransportPolicy from the command (Step 48's TURN client, `turns:` checked against the CAID root), with `matterjs-camera-viewer` on another network | 🎉 **A Matter camera viewed from outside the home** |
| **52** | Compare with esp-matter camera (KVS) on the same P4: module map, flash/RAM/PSRAM, time-to-first-frame | Numbers in Log |

---

# Track B — Required plug-ins: every remaining WebRTC concept
*Done after Track A. Later, never skipped — Matter requires all IETF-required elements of RFC 8825,
so these are needed for a conformant camera too. Each module plugs into the core, runs on desktop
and ESP32, and is broken into small steps (B1.1, B1.2, …) when we get there.*

| Module | Concepts built by hand | Read | ✅ Done when |
|---|---|---|---|
| **B1 Quality** | RTP header extensions (`mid`, `abs-send-time`, `transport-wide-cc`, `audio-level`) · TWCC + send-side BWE (GCC) → encoder bitrate · REMB · RTX · ULPFEC + RED · FlexFEC | RFC 8285, RFC 6464, TWCC/GCC drafts, RFC 4588, RFC 5109, RFC 2198, RFC 8627 | Bitrate adapts; clean video at 10 % loss |
| **B2 Video receive** | depacketize Chrome's H.264 → file · video jitter buffer, frame assembly · receiver NACK/PLI · RR stats + TWCC feedback generation | RFC 6184, RFC 3550 | `ffplay` shows Chrome's webcam |
| **B3 DataChannel (SCTP by hand)** | packet + chunks + CRC-32C · INIT/INIT-ACK/COOKIE-ECHO/COOKIE-ACK over DTLS · DATA/TSN/SACK/retransmit · DCEP · ordered/unordered + partial reliability (FORWARD-TSN) · fragmentation, rwnd/cwnd, `bufferedAmount` · stream reset | RFC 9260, RFC 8261, RFC 8831, RFC 8832, RFC 3758, RFC 6525 | Chat + 10 MB file with Chrome; Matter metadata channel `urn:csa:matter:av-metadata` |
| **B4 Connectivity** | mDNS `.local` candidate resolution · TURN over TCP/TLS, `stuns:`/`turns:` validated against the Matter CAID root · ICE-TCP | RFC 6762, mdns-ice draft, RFC 6062, RFC 6544 | Works with UDP blocked |
| **B5 Session** | renegotiation (add/remove tracks, transceivers) · stats (getStats-like) · SRTP AEAD-GCM · DTX/comfort noise | RFC 8829, W3C webrtc-stats, RFC 7714, RFC 3389 | Add audio mid-call; stats match webrtc-internals |
| **B6 Multi-party** | VP8 · SFU (forwarding, PLI/NACK routing, per-peer SRTP) · simulcast (`rid`) + layer switching · SVC temporal layers · what HEVC and AV1 change compared with H.264 | RFC 7741, RFC 7667, RFC 8853, RFC 8852 | 3-way call through your SFU |
| **B7 More codecs + split mode on hardware** | G.711 · HEVC · AV1 · VVC · AAC-LC · the split of Steps 17a–17b over a real wire — see *Product direction: a Matter companion chip*: chunking layer (pieces, CRC, priorities, pacing), **UART link** + wake pin (first), SDIO link through esp-hosted (signaling on C6/C5, streamer on P4, woken from deep sleep), media-control messages (capabilities, stream configuration, session state), snapshots with the LAN fast path, heartbeat + session resync, TLS + pairing for the TCP link | RFC 3551, RFC 7798, AOM AV1 RTP payload spec, RFC 9328 (VVC), esp-matter `split_mode` | Split-mode camera works; optional Matter codecs stream |

---

# Track C — Future (after A and B)

| Module | What | Read | ✅ Done when |
|---|---|---|---|
| **C1 Push AV Stream Transport** | *Broken into steps C1.0–C1.30 below; runs alongside Track A.* Two more sinks on the frame bus: **pre-roll ring** in PSRAM and ISOBMFF/**CMAF** muxer (fMP4: `ftyp`/`moov`/`moof`/`mdat`) for H.264 + Opus + metadata · HTTP/2 client by hand (frames, HPACK) over TLS with client certificates (mbedTLS) · DASH-IF ingest Interface-1 (CMAF) and Interface-2 (DASH/HLS) · segment and chunk durations, 4 s keyframe interval, segment numbering · triggers (continuous, motion zones, command) | spec `PushAVStreamTransport.adoc`, RFC 9113, RFC 7541, DASH-IF Live Media Ingest 1.2, ISO/IEC 23000-19 | **1080p30 live view and 1080p30 recording upload at the same time**, from one encode |
| **C2 SFrame E2EE** *(provisional in spec)* | SFrame per-frame encryption, AES-256-CTR suites, KID ratcheting, RTP SFrame packetization, RFC 9626 key-frame marking, `UpdateSession` | RFC 9605, RFC 9626, draft-ietf-avtcore-rtp-sframe | Encrypted frames decrypt end to end |

## C1 — Push AV, step by step  *(planned 2026-12-01; runs alongside Track A — see "Two lines of work")*

**What it is.** A **standalone recorder component**, the **CMAF recorder** (library `cmaf_recorder`, renamed from
`wr_pushav` on 2026-12-03): encoded frames in, CMAF segments with HLS playlists and DASH manifests, uploaded over
HTTP/2 + TLS, out. No Matter, no WebRTC and no ESP-IDF inside, with a C header on top, so any stack can feed it
(ours, KVS, `esp_peer`, GStreamer) and any receiver can take it. Every choice a protocol may fix is a setting.
**Matter's Push AV is one user**: its upload rules are an example that sets those options
(`examples/matter_push_av/`, C1.15), and its cluster lives in the Matter application (C1.25). It is the
camera-side implementation of the generic Push AV messages of the companion chip (upload settings, certificates,
trigger; events back). The track keeps its name, C1 "Push AV".

**Second goal, equal in weight: learn fMP4, CMAF, HLS and DASH properly.** Every format is taken apart first,
then written by hand, then played by a player we wrote ourselves, then by a real one, then broken on purpose.

**Decisions**
- Same repository, separate library. `cmaf_recorder` may link only the shared base, never the ICE / SDP / session code; CI builds it alone.
- **HLS before DASH**: the playlist is plain text and Safari plays it without any library. DASH follows with the same media files — that is the point of CMAF.
- Everything by hand: box reader and writer, playlists, manifests, HTTP/2 and HPACK. Espressif's existing code (esp-webrtc branch `feat/mpeg_dash_recording`: `cmaf_mux.c`, `mpd_gen.c`) is a reference to read and a comparison target, not a dependency.
- Playlist and manifest **readers** live in the test pages (JavaScript, written by hand); the camera only **writes** them (C++). hls.js and dash.js appear only as reference players.
- Receiving server for conformance: the Matter SDK's `src/tools/push_av_server`. Test video without `ffmpeg`: Step C1.2 extracts it from an existing MP4.

**What the spec fixes**  *(`PushAVStreamTransport.adoc`, spec commit `df7dce5489`)*

| Topic | Rule |
|---|---|
| Transport | HTTP/2 or newer, always TLS, always a **client certificate** (TLS endpoint = server root + client certificate, from the TLS Client Management cluster) |
| Modes | Interface-1 (CMAF only) mandatory · Interface-2 DASH and Interface-2 HLS: "SHALL support" in the text, marked provisional in the table |
| URL | `<publishing point, ends with "/">session_<N>/<track name>/segment_<M>.m4s` · init segment `<track name>/<track name>.init` · N: 64-bit, from 1, stored across reboots · M: from **1001** per track per session |
| Session | A new one on every trigger activation and whenever 5 minutes have passed since the session started; at least two segments for motion and command triggers |
| Tracks | Audio and video never in the same track · names given by the controller (1–16 characters) · up to 16 video and 16 audio streams per transport |
| Segment | `SegmentDuration` 500–65500 ms, a multiple of the stream's keyframe interval, 4000 recommended · `ChunkDuration` at most half of it, 0 = no chunks; the spec counts 144 bytes per chunk (to verify in C1.10) |
| Interface-2 HLS | `session_N/index.m3u8` (multivariant) first · per track: `index.m3u8` with `#EXT-X-PLAYLIST-TYPE:EVENT` and no segments, then the init segment, then segments in order, each with the HTTP header `X-EXTINF-duration` · last: the playlist again with every `#EXTINF` and `#EXT-X-ENDLIST` |
| Interface-2 DASH | `session_N/index.mpd` first with `type="dynamic"` and a `SegmentTemplate` · tracks (init, then segments in order) · last: the manifest again with `type="static"` and a `SegmentTimeline` listing every segment's duration |
| Triggers | Command, Motion, Continuous · motion timing: initial, augmentation, maximum and blind durations · pre-roll at least one keyframe interval · an upload always starts on a segment boundary |
| Stop | Status Inactive: drop the queue, cancel running uploads with an HTTP/2 stream reset (RFC 9113 §6.4), send the closing uploads, raise the End event |
| Also | Needs wall-clock time (else `InvalidTime`) · Begin / End events carry the session number · transports resume after a reboot · deallocate / modify during an upload → `BUSY` |
| Metadata *(feature marked provisional)* | Only when the transport enables it · codec type `urim`, content type `meta`, URI `urn:csa:matter:av-metadata` · time-synced data points: one timed-metadata track as in DASH-IF Ingest §6.6; others: a single box · payload: `AVMetadataStruct` in Matter TLV (UTC time in µs, active motion zones, black-and-white mode, up to 256 user bytes), defined in Camera AV Stream Management |
| End-to-end encryption *(in-progress text)* | **Interface-2 HLS only** (the spec rules out DASH because of weaknesses in CENC) · `AES-256-GCM` per segment, **init segment included**: 16-byte IV, ciphertext, 16-byte tag; GCM restarts at every segment; each segment encrypted right before it is sent · `EXT-X-SESSION-KEY` in the multivariant playlist, `EXT-X-KEY` before the first `EXT-X-MAP` · key URI `<SchemeURI>:KID_<KID in uppercase hex>.key`; key files are never uploaded · optional ratchet, checked at each segment send once `RatchetTime` minutes have passed: `NextBaseKey = HKDF-Expand(HKDF-Extract("", key), "Matter PushAV 1.0 Ratchet", 32)` with SHA-256, the low `RatchetBits` bits of the KID count the steps, a new `EXT-X-KEY` goes before that segment's `EXTINF` · a key roll through `ModifyPushTransport` resets the count |
| Taken as final | Decided 2026-12-06: whatever the spec text contains counts as final, including provisional and in-progress parts (metadata, encryption, the `AmbientContext` trigger) |

### Phase R — read the real thing  *(needs nothing from Track A)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **C1.0** ✅ | Build split: `wr_base` (platform, core, crypto) out of `wr`, on the desktop and as an ESP-IDF component; Push AV targets in `cmake/pushav.cmake`, defined before `wr` exists; `-DWR_PUSHAV_ONLY=ON` builds the Push AV line alone in `build-pushav/` (also a CI job) | — | All existing tests still pass on the Mac and the P4; the Push AV-only build contains no WebRTC code (the library itself gets its first file in C1.1) |
| **C1.1** ✅ | **MP4 box reader** + `mp4_dump`: size / type headers, 64-bit and to-end-of-file sizes, version + flags, which boxes contain boxes, `ftyp` brands | ISO/IEC 14496-12 §4 | Box trees of a plain MP4 and of a fragmented MP4 recorded by Chrome (`web/record.html`), side by side |
| **C1.2** ✅ | **Sample tables** of a plain MP4: `stsd` → `avc1` + `avcC`, `stts`, `stsc`, `stsz`, `stco`, `stss`, `ctts`; `mp4_extract` writes the video track as an Annex-B `.h264` file | 14496-12 §8.5–8.7, 14496-15 §5 | Per-sample table (offset, size, time, keyframe); the extracted file is our test clip (also for Steps 27 and 30). Why this layout cannot be written live |
| **C1.3** ✅ | **Fragments**: `mvex` / `trex`, `mfhd`, `tfhd`, `tfdt`, `trun`; defaults and per-sample flags | 14496-12 §8.8 | Per-fragment timeline of the Chrome file: decode time, sample sizes, keyframes |
| **C1.4** ✅ | **Media Source by hand**: `mp4_split` cuts a fragmented file into init + media segments; a page appends them to a `SourceBuffer`; the codec string `avc1.PPCCLL` | W3C Media Source Extensions, RFC 6381 | The page plays a real fragmented file piece by piece; eight experiments (no init, reverse order, a missing segment, sequence mode, joining mid-stream, codec strings), each with its prediction |
| **C1.5** ✅ | **CMAF rules**: `cmaf_check` — header, fragment, chunk, segment; brands; one track per file; every segment starts with a keyframe; decode times continue | ISO/IEC 23000-19 §7 | Report for a public CMAF stream and for the Chrome file (what Chrome does differently) |
| **C1.6** ✅ | **HLS, reading**: a public fMP4 HLS stream taken apart by hand; own minimal player page: fetch playlist → parse tags → init (`EXT-X-MAP`) + segments → Media Source | RFC 8216 §4 | Own player plays the public stream; every tag in its playlists explained; Safari plays the same URL natively |
| **C1.7** ✅ | **DASH, reading**: a public DASH stream taken apart; own minimal player page: manifest → Period / AdaptationSet / Representation → `SegmentTemplate` URL and time maths → Media Source | ISO/IEC 23009-1 §5, DASH-IF IOP | Own player plays the public stream; dash.js agrees |

### Phase W — write our own  *(needs Steps 26–27: the H.264 parser in `src/h264/`)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **C1.8** ✅ | Box writer + **init segment**: `ftyp` + `moov` (empty sample tables, `mvex`), width / height / profile taken from the SPS | 23000-19 §7.3 | `mp4_dump` of ours next to Chrome's; `cmaf_check` passes |
| **C1.9** ✅ | **Media segment**: `styp` + `moof` + `mdat`; start codes → length prefixes; durations from capture times; keyframe flags; `tfdt` | 14496-12 §8.8, 14496-15 §5.3 | Init + segments in one file play in Chrome and QuickTime; a wrong data offset or missing `tfdt` breaks as predicted |
| **C1.10** ✅ | **Segmenter and chunks**: cut at keyframes every `SegmentDuration`; `ChunkDuration` → several `moof` + `mdat` per segment; bytes handed out as they are produced, no whole-segment buffer | 23000-19 §7.3.3 | Own Media Source page plays segments one by one; chunk overhead measured against the spec's 144 bytes; memory per track stays flat |
| **C1.11** ✅ | **HLS, writing**: media playlist for finished segments, then growing (`EVENT`) and closed (`ENDLIST`); multivariant playlist with `CODECS`, `RESOLUTION`, `BANDWIDTH` | RFC 8216 §4.3–4.4, §6.2 | Safari and the own player play our stream from `http_server`, while growing and after it is closed |
| **C1.12** ✅ | **DASH, writing**: static manifest with `SegmentTemplate` + `$Number$`; dynamic manifest (availability start time, update period); dynamic → static with `SegmentTimeline` | 23009-1 §5.3, DASH-IF Ingest §7 | dash.js and the own player play the same media files HLS used — one set of files, two descriptions |
| C1.13–C1.14 | *Moved after the Matter work (decided 2026-12-07): HLS encryption is now C1.26, the metadata track C1.27. Neither is needed for a working Matter example.* | | |

### Phase U — ingest and upload

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **C1.15a** ✅ | **From the SPS** *(after S1)*: picture size read from the SPS (a given size is only a check), one start-code scanner (`mp4::split_annex_b()` wraps `h264::split_annex_b()`), High profiles in `avcC` (chroma format, bit depths); the tools take size and frame rate from the stream (`--fps` overrides the VUI hint) | H.264 §7.3.2.1.1, 14496-15 §5.3.3.1 | Tool output byte-identical for the Baseline/Main clips; both High clips pass `cmaf_check`, `ffprobe` and `ffmpeg` agree; tests on the Mac and the P4 |
| **C1.15b** ✅ | **Standard upload sequences** (`src/ingest/`, generic): DASH-IF Live Media Ingest Interface-1 (CMAF, MPD first optional), Interface-2 HLS and DASH — which requests, in which order, under which name and content type (Table 6); names from templates (`$RepresentationID$`, `$Number$`), checked with the real track ids; manifests after every segment or only at start and end; a hook for a protocol's own headers; `cmaf_ingest` writes the uploads as a list, the bodies and the receiver's final tree | DASH-IF Ingest v1.2 §5–7, RFC 8216, 23009-1 | The order and naming rules as unit tests; the trees play (ffmpeg: HLS, GPAC: DASH, 250/250 frames); Mac (ASan + UBSan) and P4 |
| **C1.15c** ✅ | **Segments as DASH-IF asks**: `prft` before every `moof` (SHALL), `btrt`, `styp` brand `lmsg` on the last segment (added by the ingest session, which still holds it) and `cmfl` before later chunks, `avc3` as an option (`avc1` stays default: Apple's HLS rules), an epoch timeline as an option (segment K = K × SegmentDuration since 1970, live MPD anchored at 1970) | DASH-IF Ingest §6.2–6.3, §6.9 | GPAC (`MP4Box -diso`) reads every new box; ffmpeg and GPAC decode all frames of avc1, avc3 and epoch output, pixel-identical; DASH-IF Conformance Tool (Docker via Colima): every CMAF 3rd-edition and global check passes on avc1, avc3, epoch and the live epoch MPD — after `trun` became version 1 (§9.2.1, the one real finding); its other failures are profiles we do not claim (DVB, HbbTV, Low-Latency, CTA-WAVE). Note: no tool checks `prft`/`btrt`/`lmsg`/`cmfl` — only livesim2 reacts to `lmsg` (C1.15d) |
| **C1.15c2** ✅ | **Filler segments (`slat`)**: on input loss, DASH-IF says the source SHALL keep the track going with valid filler segments, marked `slat`. Two pictures written bit by bit from the stream's SPS and PPS (`src/mp4/filler`): a P slice of P_Skip macroblocks (the last picture again, ~7 bytes) and a mid-grey IDR (I_16x16 DC, one byte per macroblock). `IngestSession::fill()` from a timer, and `push()` after a jump in time: the interrupted segment ends frozen (not slat), further segments are grey IDR + repeats (slat); frames that come back wait for a keyframe, which starts a segment. CAVLC only (the P4): CABAC, interlaced, POC type 1 are refused with a message | DASH-IF Ingest §6.2 item 18; H.264 §7.3.3–7.3.5 (slice header, `mb_skip_run`, `I_16x16`) | Every picture parsed back with Track A's slice parser, macroblock by macroblock; a 3.5–6.2 s gap in a Baseline clip decodes in ffmpeg and GPAC as 250 frames, real / frozen / grey Y=U=V=128 / real, both decoders identical; `slat` on exactly the filler-only segments; Conformance Tool CMAF checks pass. livesim2 marks them as slate in C1.15d |
| **C1.15d** ✅ | **Standard receivers**: `apps/ingest_push.sh` replays `uploads.txt` with curl, in order, stopping at the first non-2xx; livesim2's `cmaf-ingest-receiver` (Interface-1) and nagare-media ingest (Interface-2, and its deprecated Interface-1 long POST as a chunk-parser check), built from source and run in Docker on a private network (plain HTTP; mutual TLS is C1.18's) | DASH-IF Ingest §5–7 | Every upload accepted by both. livesim2: stored tracks decode to the same 250 frames as ours (plain, gap, chunked), init stored unchanged, MPD bandwidth from our `btrt`, `lmsg` logged once. nagare: Interface-2 trees byte-identical to ours; its chunk parser accepts our `styp`/`prft`/`moof`/`mdat` chunks, frames identical. Found: no receiver acts on `slat`; livesim2 numbers segments by `mfhd` from 0 (`startNr: 1` for us) and expects +1 per SEGMENT — our `mfhd` stays +1 per `moof` (ISO; nagare agrees), so livesim2 writes no MPD for chunked input |
| **C1.15d2** | **Apple `mediastreamvalidator`** on the HLS trees (every-segment and start-and-end, avc1 and avc3) — when the Apple tools are installed | Apple HLS Authoring Spec | No must-fix issues; anything Apple calls "should" noted against its spec |
| **C1.15e** ✅ | **Matter's ingest rules as an example** (`examples/matter_push_av/`: target `cmaf_matter`, program `matter_push_av`), which *uses* `src/ingest` and only sets Matter's options — nothing Matter in the library (it gained one generic call, `segment_due()`): `session_N/<track>/segment_1001.m4s`, `<track>/<track>.init`, `index.m3u8` / `index.mpd`, manifests only at start and end, `X-EXTINF-duration` on HLS segments, Interface-1 without MPD; SESSIONS: a new one after five minutes or on a trigger, at a segment boundary, each with its own manifests and init and segments from 1001; Matter's limits checked (names 1–16 and unique, ≤ 9999). Audio examples and DASH with several tracks wait for audio (C1.28); filler does not roll sessions yet (a camera silent for over five minutes — with the camera wiring). `apps/ingest_tool.h` shared with `cmaf_ingest` (its output byte-identical) | spec §CMAF Ingestion (PushAVStreamTransport.adoc) | Unit tests reproduce the spec's lists exactly for single track and three sessions in all three interfaces, and its multi-stream lists without audio; a 10 s clip in three 4 s sessions decodes to the source's 250 frames in all three interfaces (ffmpeg needs `-allowed_extensions` for `.init`, as push_av_server's own ffprobe call does); chunk overhead 104 bytes, 156 with `prft` and `styp` (Matter says 144) |
| **C1.15f** ✅ | **Matter's reference server** (`push_av_server`, for the Matter part only): a Python 3.12 venv with its Hypercorn patch, its certificates, strict mode, `localhost` only; `apps/ingest_push.sh` passes curl options (`--http2`, client certificate); the server's older HLS rule (no type, then `VOD`) as `TransportConfig::reference_server_playlists` / `--reference-server`, off by default | the server's `validation.py`, `api.py` | Interface-1 (plain, chunked) and DASH, three sessions each: no errors. HLS: the spec's `EVENT` is refused by the server's rule, and EVERY segment is refused by a confirmed bug — `X-EXTINF-duration` looked up case-sensitively in a dict of lowercase (HTTP/2) names. With that one line fixed in a scratch copy, HLS with one and two tracks over three sessions passes. Re-checked on connectedhomeip `master` (2026-12-08): Interface-1 (with its newer session checks) and DASH pass, both HLS issues still there. Why CI never sees them: the Linux camera-app supports Interface-1 and DASH only, the `TC_PAVST_*` tests never pick HLS, and Interface-2 (DASH, HLS) is still provisional ("P, M") in the spec. Both issues written up for upstream (`build-cmaf/receivers/push_av_server_issues.md`), filing left to the user |
| **C1.15g** ✅ | **The server checks, repeatable** — no copy and no patch of any server: `apps/pavs_check.py` runs Matter's reference server UNCHANGED (from the checkout, or `--master` from a shallow clone) with its venv and Hypercorn patch made once, pushes the Matter example's uploads over HTTP/2 with a client certificate, and compares the server's verdict with written expectations (Interface-1 and DASH pass; HLS refused, at the known upload, for the known reason — so a server change shows up as "not as expected"). `apps/receivers_check.py` runs livesim2 and nagare-media in Docker on a private network: the generic outputs, and Matter HLS through nagare (stored byte-identical, every session decoding to the source) | C1.15d, C1.15f | Both scripts: everything as expected, on the checkout and on `master` (d1c0f42). Matter's own HLS rules stay with the unit tests (C1.15e) |
| **C1.15h** ✅ | **Patching the reference server — for testing, documented**: `apps/pavs_patches/` holds one patch per server issue (0001: `X-EXTINF-duration` case-insensitive; 0002: the HLS playlist rule of the current spec, `EVENT` first and `ENDLIST` last) and a README with the rules and the full write-up for upstream. `pavs_check.py --patched` / `--patch 0001` apply them to a THROWAWAY copy in `build-cmaf/` — never the checkout, never this repo's tree; the unchanged server stays the certification-like run. A patch that stops applying stops the run: upstream changed that code | the server's `validation.py`; the spec's Interface-2 HLS rules | Every combination as expected (unchanged, 0001, 0002, both), on the checkout and on `master`: with both patches our spec-conformant HLS passes completely, one and two streams over three sessions; Interface-1 and DASH pass in every run |
| **C1.16** ✅ | **HTTP/2 framing** (`src/http2/`): connection preface, 9-byte frame header, every frame type written and read (an incremental reader), SETTINGS with validation and ACK, PING, GOAWAY, HEADERS + CONTINUATION reassembly, padding, received body bytes given back to the windows at once; the connection rules as a SANS-I/O state machine (bytes in, bytes out, callbacks) — every broken rule a GOAWAY with its error code; tools `h2_server` / `h2_client` (h2c, prior knowledge, 127.0.0.1) printing every frame. Before HPACK the server answers with the one-byte header block `88` (`:status 200`, static entry 8) | RFC 9113 §3–7 | `curl --http2-prior-knowledge` (GET, and PUT of 30 000 and 100 000 bytes) and nghttp2's `nghttp -v` talk to our server (nghttp decodes our `:status 200`); our client talks to our server and to `nghttpd`; unit tests byte for byte and every GOAWAY rule; Mac (ASan + UBSan), P4 build |
| **C1.17** ✅ | **HPACK** (`src/http2/hpack`): prefix integers, the 61-entry static table and the dynamic table (newest first, entry = name + value + 32, eviction, size updates only at a block's start), the five representations, Huffman both ways (canonical-code decoding, no big table), every malformed input refused (COMPRESSION_ERROR); a deliberately simple encoder (static entries as one byte, other headers as literals WITHOUT indexing — never indexed when sensitive — Huffman when shorter, names lowercased). The static table, the Huffman code and the Appendix C test vectors are GENERATED from the RFC text by `apps/gen_hpack_tables.py`, which checks its own parse (61 entries, 257 canonical codes, every table size). The tools decode and encode with it | RFC 7541 | All 16 Appendix C examples decode byte for byte with the right dynamic table after each (eviction in C.5/C.6); curl's and nghttp's request headers decoded, nghttp's 2nd and 3rd requests (14 bytes, 4 dynamic-table references) too; curl and nghttp read our responses; `nghttpd`'s 83-byte response decoded; a Matter upload's request headers: 97 bytes (127 without Huffman); Mac (ASan + UBSan), P4 build |
| **C1.18a** ✅ | **Streams and flow control** in `Connection`: stream states (idle → open → half-closed local/remote → closed), stream errors (RST_STREAM, the connection lives on) versus connection errors (GOAWAY), how a stream closed decides what late frames mean (our reset: ignored; the peer's: STREAM_CLOSED; normally: connection error), our concurrent-stream limit (REFUSED_STREAM — the header block still handed over for HPACK); flow control when SENDING: connection and stream windows, DATA queued per stream and sent in turns as WINDOW_UPDATEs come, SETTINGS_INITIAL_WINDOW_SIZE shifting every window (also below zero), windows above 2^31-1 refused; when receiving: windows checked and given back at once. `src/http2/message`: well-formed requests, trailers and responses (lowercase names, pseudo-headers first and once, connection-specific fields, te, :path, content-length). `h2_server` checks requests, counts bodies against content-length, sends no body for HEAD, closes TCP after a connection error | RFC 9113 §5, §6, §8 | **h2spec: 146 of 146** (from 109 before), also against the ASan + UBSan build with no report; curl (GET, a 300 000-byte PUT), nghttp (three requests on one connection), our client; unit tests for windows (1 byte, negative, overflow), turns (exact frame order), every stream-state rule, refused streams, messages |
| **C1.18b** ✅ | **The upload client** (`src/http2/client`): requests (waiting, in order, for the server's MAX_CONCURRENT_STREAMS), body writes queued by the windows, end, cancel (RST_STREAM CANCEL), backpressure (`writable()` / `on_writable` around a high-water mark), responses checked, failures told with whether a retry is safe (REFUSED_STREAM, above a GOAWAY's last stream). **Streaming** (`StreamingUploadSink`, `IngestConfig::stream_segments`): decided 2026-12-08 for memory, latency and spec — segments are sent while being made wherever nothing needs the whole segment first (Interface-1, DASH, generic HLS); Matter HLS (its `X-EXTINF-duration` needs the duration) goes whole, automatically. The segmenter writes a segment's `styp` with its first `moof` (nothing leaves earlier anyway), so `slat` still fits at the start and `lmsg` goes in-band: the last chunk's `styp`, or the segment's own for a one-chunk last segment. Tool `h2_upload`: `replay` (in order, each after the previous answer — the upload order is a rule; `--parallel` for multiplexing) and `live` (a clip played as a camera in real time) | RFC 9113 §5, §8.1; DASH-IF Ingest §6.2 | Live: each segment's request opens with the segment, every 500 ms chunk leaves 1-7 ms after its last frame was captured; cancel mid-segment arrives as RST_STREAM CANCEL; streamed segments byte-identical to whole ones but for where `lmsg` sits; replays of the Matter and generic outputs answered 200 in order; h2spec still 146/146; Mac (ASan + UBSan), P4 build |
| **C1.18c** ✅ | **Our receiving entity**: `src/ingest/receiver` (sans I/O: method, path, content type, body in → status, reason, store/remove out) — 404 outside a publishing point, 403 for `..`/`.`/empty parts/query, 415 when the content type is not Table 6's for the extension (or none, or an unknown extension), 412 for a segment whose track (its folder) has no CMAF header yet, 400 when `check_cmaf` refuses the header or header + segment, or `parse_mpd`/`parse_master`/`parse_media` cannot read a manifest; 201 new, 200 replaced, DELETE removes. Header or segment told by content (`ftyp`+`moov` vs `styp`/`moof`/`prft`), not by name. Decode-time gaps/overlaps between a track's segments are reported, not refused; a resend of the last segment is a retry (§5.3), not an overlap. Tool `h2_receiver` (h2c on 127.0.0.1): `h2_server`'s HTTP/2 handling + the core, stores the tree, answers the reason as text. `receivers_check.py` runs it as the third receiver. Mutual TLS in C1.19 | DASH-IF Ingest §5.2, §5.3, §6, §7.1.1 | Valid uploads: all nine cases (Interface-1 plain/gap/chunked, HLS, DASH, Matter HLS one and two streams) accepted over HTTP/2 with no problem reported; stored trees byte-identical to ours (so to nagare's); Interface-1 tracks decode to livesim2's 250 frames. Invalid uploads (ours / livesim2 / nagare): segment before header 412 / 500 / 201; wrong content type 415 / 200 / 201; truncated segment 400 / 400 / 201; `..` path 403 / 200 / 201; unreadable MPD 400 / 200 / 201; unknown extension 415 / 400 / 415 — the two reference receivers check little; both resolve `..` inside their storage (another channel / inside the stream) instead of refusing it. Mac (ASan + UBSan, the receiver live too), P4 build |
| **C1.19a** ✅ | **TLS sessions, HTTP/2 over TLS** *(Step 19: mbedTLS 4.1.1 in both builds)*: `src/tls/session` — one TLS connection, sans I/O like `http2::Connection` (records in → plaintext out, plaintext in → records out), client and server roles. Rules for EVERY user (library = mechanism, a profile = policy; decided 2026-12-08): the server is always checked (chain to `trust_roots`, `server_name` as DNS or IP SAN, dates) with no switch to turn it off; the client certificate is optional in the library (DASH-IF §5.2 allows Basic/Digest/certificate) and made mandatory by a profile — Matter's adapter (AllocatePushTransport: CCDID null → InvalidTLSEndpoint; clock unset → InvalidTime); no option in product code disables checking in either direction. TLS 1.3 by default (Matter: nothing earlier), `min_version = tls1_2` opt-in (DASH-IF: Mozilla intermediate), ECDHE + AES-GCM only, ephemeral key exchange only (forward secrecy), P-256 first (P4 hardware), ALPN must be agreed, ≤ 4 KB of data per record on every platform, the peer's certificate not kept (fingerprint SHA-256 and subject taken while it is checked), the private key as DER or a PSA key id. Failures name their cause, including the clock not set. Tools: `h2_upload --tls`, `h2_receiver --tls` (asks for a client certificate; none → 403 per upload; a bad one ends the handshake; `--client-cert optional|none`), `apps/gen_test_certs.py` (test set, `tests/tls_test_certs.inc`), `pavs_check.py --client ours`, TLS pass in `receivers_check.py`. P4: TLS 1.3 and HAVE_TIME_DATE switched on (`esp32/mbedtls.defaults` — before, the P4 never checked certificate dates). **Split** (for C1.25): TLS and the private key live where the upload happens (streamer / P4); every TLS input is plain data (DER, hostname, port, key reference) that can cross the link; Matter names stay in the adapter | RFC 8446, RFC 9113 §9.2, RFC 7301, RFC 6066; Matter TLS Compatibility, Push AV §TLS; DASH-IF Ingest §5.2 | **push_av_server unchanged, with OUR client** (TLS 1.3 + HTTP/2 + HPACK, its RSA-2048 hierarchy, its RSA device key): every case as with curl (Interface-1, DASH pass; HLS refused at the two known issues; all pass `--patched`), our client certificate stored with every upload. Our receiver over TLS: all nine cases byte-identical, no certificate → 403, nothing stored. Interop: curl (LibreSSL) PUT → 201 / 403 without certificate; openssl `s_client` (needs `-cert_chain` for the intermediate — without it correctly refused) and `s_server` (requires a certificate: our client reads `certificate_required`; verifies our 3-level chain; TLS 1.2-only: `protocol_version`). Found: an mbedTLS SERVER sends a mid-handshake refusal under its handshake keys and cannot read a client's mid-handshake alert — both arrive as an undecryptable record; messages name the likely cause, and our receiver answers 403 instead. 8 unit tests; Mac (ASan + UBSan, the tools live too); P4 build |
| **C1.19b** ✅ | **The device's certificate flow** (TLS Certificate Management). Generic, in the library (`src/tls/keys`): a P-256 key made INSIDE PSA (volatile, or persistent under an id — files on the desktop, NVS on the ESP32), never exportable (only the public point: 65 bytes); `make_csr` (PKCS#10 DER, signed in PSA); `sign_raw`/`verify_raw` (Matter's ec-signature: r ‖ s, 64 bytes — deterministic ECDSA, RFC 6979); `read_csr` (the controller's check: its own signature — mbedTLS 4 keeps the parsed signature private, so it is read from the bytes after the CertificationRequestInfo); `is_certificate`, `certificate_key`, `fingerprint`; a session now refuses a certificate that is not for its key at `start()`. Matter's rules, in the adapter (`examples/matter_push_av/client_certificates`): ClientCSR (nonce 32 bytes, MaxClientCertificates per fabric → RESOURCE_EXHAUSTED, node-unique CCDIDs, rotation reuses the key, collisions discarded → DYNAMIC_CONSTRAINT_ERROR), ProvisionClientCertificate (3000 bytes, 10 intermediates → CONSTRAINT_ERROR; NOT_FOUND; ALREADY_EXISTS by fingerprint; invalid or another key's certificate → DYNAMIC_CONSTRAINT_ERROR), RemoveClientCertificate (the key goes too), `identity()` for a TLS endpoint. "The certificate is for this key" uses public keys only: in the split the table sits on the control side, the key on the streamer. Tools: `tls_device` (persistent key, CSR PEM, nonce signature), `h2_upload --psa-key`, `pavs_check.py --client ours --device-key` | RFC 2986, RFC 6979, RFC 5280; Matter TLS Certificate Management, TLS Compatibility | **Matter's flow against push_av_server unchanged:** our PSA key's CSR signed by `/certs/{name}/sign` (it ignores our subject — as the spec warns — and never checks the CSR's signature), every case as expected with that certificate and the key inside PSA, our certificate stored with each upload. `openssl req -verify`: our CSR OK. Someone else's certificate with our key: refused before connecting. Found: `destroy_key` silently did nothing in a program that had not started PSA yet (the unit tests had) — fixed. 7 unit tests; Mac (ASan + UBSan); P4 build |

### Phase C — the component  *(needs Steps 30–31: frame type, frame bus, capture time)*

| # | Build | ✅ Done when |
|---|---|---|
| **C1.20a** ✅ | **The uploader** (`src/upload/`): an ingest session's requests over ONE connection to the publishing point, TCP → TLS 1.3 → HTTP/2, sans I/O (`Uploader`, a `StreamingUploadSink`) plus a socket driver (`SocketDriver`: non-blocking connect with a deadline, wr_base's EventLoop and TcpConnection; works on lwIP). DASH-IF §5.3/§6.2 as rules: **order** — segments overlap, a manifest or CMAF header waits until everything before it is answered; **connection** — opened when needed, connect timeout ≈ a segment (4 s), backoff 1-2-4…30 s; **resend window** — streamed segments leave chunk by chunk AND a copy stays until answered, within a byte budget (default 3 MB ≈ 3 segments); past it the oldest copies go (cut short then = lost, `on_lost`, recording goes on at the live edge); **answers** — any error answer resends the track's CMAF header first; 5xx/412/REFUSED_STREAM/GOAWAY resent (≤ 4 attempts), 400/403 resent once then failure, 404/415 and TLS certificate/version/ALPN problems fail at once (settings, not outages). `parse_url` keeps Matter's publishing-point rules (https, no `?`/`#`, ends with `/`). Tool `upload_check` (the product path live) | DASH-IF Ingest §5.2-5.3, §6.2; RFC 9113 | In memory (our TLS + HTTP/2 server + `ingest::Receiver`, fake clock): every interface stored whole over TLS, no manifest ever overtook an unanswered request; a lost connection resends what was cut short (header first); 503 + 412 → header, header, third attempt; 403 twice / 404 / an untrusted server → failed with the reason; a long outage loses the oldest segments within the budget and the newest arrive; connect timeout. **Live** (real sockets, our TLS receiver): all three interfaces with 500 ms chunks, connected in 15 ms, nothing lost; the receiver stopped mid-recording for 3-7 s and restarted → refused connects seen at once, backoff, reconnect, header then the cut-short segment (attempt 2), every segment stored, 0 lost, no gap — also with the ASan build. Found and fixed: the header was queued AFTER the segment it must precede (the test's exact order caught it); the uploader's clock started at 0 (connect deadline already past); a refused connect arrives as POLLHUP, which the loop gives only to readable watchers. Mac (ASan + UBSan); P4 build |
| **C1.20b** ✅ | **Recorder API**: `src/recorder/recorder` (C++) and `cmaf_recorder.h` (C). The recorder owns ONE thread and event loop (or runs on the app's; pinned to a core — 0 on the P4); `push_frame(track, Annex B, capture_us, keyframe)` from any thread copies and posts, never blocks; frames before a track's first keyframe dropped; SPS/PPS from the first keyframe unless given; decode time = capture time since the first keyframe at 90 kHz, UTC = the clock at that keyframe + the same offset; a bounded frame queue (4 MB) that drops whole groups of pictures; `stop()` = last segment, closing manifests, the uploads drained. Events: started, connection, uploaded, lost, dropped, problem, failed, stopped. The recorder drives an `ingest::Producer` (src/ingest/producer.h): `session_producer()` (IngestSession, generic DASH-IF) or `matter_push_av::producer_factory()` / `cmr_matter_profile()` (Transport: sessions, Matter's names) — the library never names Matter. Each profile also gives its **resend rules** (`UploadRules`): DASH-IF resends the CMAF header after any error and objects that got 400/403. Matter says nothing about retries (its upload order, S:142, is the normal flow), so its profile keeps DASH-IF's; only `reference_server` (renamed from `reference_server_playlists`: ONE switch for every adaptation to push_av_server — a certification tool, not a production server such as SmartThings) turns both off, because that server refuses an init after segments started and a segment number it judged. A gap the filler cannot fill (unreadable slices: CABAC, synthetic) is now left and reported, never fatal. `apps/pushav.c` (plain C, its own Annex B splitter), `apps/link_check.sh` | DASH-IF Ingest §5.2-5.3; Matter Push AV (upload order) | **No WebRTC and no Matter SDK in `pushav`** (link_check: no `wr::dtls/ice/pc/rtp/sdp/srtp/stun`, `wr::media`, `wr::link/signaling/video`, `chip::` symbols). **push_av_server unchanged, through the recorder** (`pavs_check.py --client pushav`, Matter profile): every case as expected (one stream: the two-stream case skipped), each refusal reported once with the server's reason; `--patched`: HLS passes; `--device-key`: the PSA key and the server-signed certificate through the C interface. **Generic profile** into our TLS receiver: every interface's stored track decodes to exactly the source's 250 frames. Found: DASH-IF names HTTP/1.1 (§5.2), livesim2 and nagare speak only that, the recorder only HTTP/2 — see C1.20c. 6 recorder tests (a real socket on 127.0.0.1, a second pushing thread, the queue, Matter's names, failure), +1 uploader test; Mac (ASan + UBSan, pushav live too); P4 build |
| **C1.20c** *(proposed 2026-12-08)* | **HTTP/1.1 for generic DASH-IF receivers**: DASH-IF Live Media Ingest names HTTP/1.1 (§5.2 item 1) with chunked transfer for low latency (§5.2 item 21, §6.2 item 4) and a persistent connection per track; livesim2's and nagare's receivers (and many CDN ingest points) speak only that. An HTTP/1.1 transport under the same Uploader rules (order, resend window, statuses): one connection per track, chunked bodies, a zero-length chunk to end; Matter keeps HTTP/2 (it requires it). Chosen per publishing point (ALPN: `h2` when offered, else HTTP/1.1; plain http:// by setting) | DASH-IF Ingest §5.2, §6.2; RFC 9112 | The recorder records to livesim2 and nagare directly (no curl): the same checks as C1.15d/g pass |
| **C1.22** ✅ | **Clips in the recorder** (next — reordered and revised 2026-12-08). Upstream camera-app's `PushAVTransport` (kept near-verbatim in C1.25, what `TC_PAVST_*` checks) owns WHEN: triggers, initial / augmentation / max / blind durations, command checks (incl. `MaxPreRollLen` → InvalidPreRollLength), PushTransportBegin/End. It drives a clip recorder (`Start`, `Stop`, `PushPacket`, an extendable clip length, status, an on-stop callback). So C1.22 teaches OUR recorder clips, generically: armed while frames flow; `begin_clip(duration)` asks the app for a keyframe (`on_keyframe_needed` → FrameBus::request_keyframe) and the clip starts there — a new segment at the trigger, so none lands mid-segment and no pre-roll is needed (Command, Motion, Continuous are all mandatory, TransportTriggerTypeEnum M; pre-roll is optional, C1.21 later); `extend_clip(until)`; `end_clip()` or the end time: last segment, closing manifests, uploads drain; continuous = a clip without an end (5-minute sessions already in Transport); Matter's session numbers continue across clips; events clip_started / clip_ended | 5 clip tests (the camera's capture times as the clock): a clip begins at the asked-for keyframe and holds exactly its length (30 frames for 1 s); frames between clips are not even taken; extend_clip and a second trigger lengthen it; Matter sessions 1-2-3 (a 2.5 s clip with 1 s sessions) then 4 for the next clip, the app told 4 then 5; an encoder that ignores the request → the next own keyframe, the frames between counted; end_clip cancels a pending clip or ends a running one; frames stop → the clock ends it. Live (pushav --triggered, TLS): two clips at the file's next keyframes, 50 and 63 frames, decoded; **push_av_server**: two clips → session_1, session_2, all accepted. Found: on the app's loop stop() overtook a queued begin_clip — now queued too. C API: cmr_begin_clip / cmr_extend_clip / cmr_end_clip, `triggered`, `on_keyframe_needed`, CLIP_STARTED / CLIP_ENDED; pushav --triggered --clip START:LENGTH. Mac (ASan + UBSan); P4 build |
| **C1.22b** ✅ | **A browser player on our recordings** (tooling, 2026-12-08): `apps/serve_cors.py` serves a receiver's folder to a browser — HTTP/1.1 (browsers speak HTTP/2 only over TLS, and would not trust our test CA), persistent connections, CORS, the `Date` header EXPOSED (the live MPD's UTCTiming http-head reads it), manifests not cached; `apps/player_demo.sh live|clips` runs receiver + server + pushav and prints the URL for the DASH-IF reference player (dash.js) | DASH-IF IOP (live MPD, UTCTiming) | GPAC as a second DASH client over HTTP: the finished recording (500 frames), joining LIVE mid-recording (segments 4 → 7 as they came, 200 frames in 8 s = real time), a finished clip (200 frames). Found: Python's server spoke HTTP/1.0 (closed after every file — GPAC failed each segment); the script's foreground sleep held off Ctrl-C |
| **C1.24a** ✅ | **The P4 camera, recorded** *(reordered 2026-12-08: before C1.23 — recording alone does not need the upload queue)*: our own app `esp32/recorder_demo` — Wi-Fi through the C5, NVS, SNTP (three servers, one by address); Track A's `CameraSource` → `FrameBus` → `Recorder::push_frame` (with the camera's frame index), `on_keyframe_needed` → `request_keyframe()`; the recorder thread on core 0; TLS with the committed test certificates to `h2_receiver --bind <Mac>`; continuous or `-DWR_RECORDER_MODE=clips`; a status line (frames, drops, losses, late frames, upload backlog, CPU per core, heap). Tools: `gen_test_certs.py --pem-from-inc`, `h2_receiver --bind` | — | **The P4 camera plays live in the dash.js reference player** (~10 s behind: dash.js's own safety margin + 2 s segments — low latency later). Clips mode: 8 clips, each starting on a real camera IDR 76-79 ms after the request, each complete (5 × 50 frames, final static MPD 10.000 s). 0 lost, 0 late. CPU: core 0 25-33 % during a clip (the recorder thread 17-23 %), 3-4 % between clips; core 1 (camera) 4-11 %. Memory flat: PSRAM ~16-17 MB free, internal 337 KB (lowest 209 KB). **Found and fixed:** (1) the HTTP/2 connection kept the send-buffer capacity of its last 128 closed streams — PSRAM drained at the video bitrate until an allocation aborted (Mac: 18 → 33 MB for 20 → 60 s, now flat 12.8 MB); (2) lwIP's default TCP send buffer (5760 B) at the measured 34 ms round trip carries ~1.35 Mbit/s — below the camera's rate; one segment in three lost after two minutes → 32 KB in the app; (3) the fallback clock was the Mac's LOCAL build time read as UTC (5.5 h ahead) — a live player then waits for a stream 'starting in hours'; (4) one late camera stamp (the camera stamps at dequeue) was taken for a gap — filler and dropped frames, ~4 s frozen; now the frame index tells late from lost (`contiguous`); (5) a stale backlog figure between clips. Noted for Track A: after an abort the software reboot leaves the H.264 encoder timing out (`H264_ENC.HW: Timeout`, then the watchdog) — a full power cycle clears it. On this board a P4 flash needs a power cycle of BOTH cables (the C5 has its own USB power) |
| **C1.23a** ✅ | **A slow uplink, bounded**: the uploader keeps at most the resend budget (3 MB) of copies and at most a high water (64 KB) per stream inside HTTP/2 — the rest of a copy follows as the window opens; END_STREAM only after the whole copy. When the budget is full, in order: the oldest segment not sent at all, a copy already all in HTTP/2 (it still arrives), the newcomer itself, and only last a segment being sent (the one with the fewest bytes out). A lost segment is **replaced by filler** of the same number and span (grey picture, brand `slat`, `lmsg` if last), uploaded where the lost one was — every segment the manifests name exists, in order, and a player never meets a 404. `Recorder::set_upload_rate()` / `cmr_set_upload_rate()` / `pushav --upload-rate` (token bucket in the socket driver), stats `replaced`, `memory_bytes` | — | Mac, 2.94 Mbit/s clip at half rate: 13 of 20 segments whole, 7 replaced, none cut while sending, 0 receiver problems, peak RSS 15.3 MB; GPAC plays 1000/1000 frames with 0 404s. **P4 camera at 800 kbit/s** (camera ~4-6 Mbit/s): every 4th-5th segment arrives whole (≈ the rate's share), the rest grey substitutes, all in order, 0 receiver problems; memory flat at the budget (2-3 MB); core 0 ~40 %, recorder thread ~22 %. **Found on the P4 and fixed:** (1) a whole 1.5 MB segment arriving while another was 90% sent made the budget cut the one nearly done, then let the newcomer go too — 66 of 67 segments lost; (2) substitutes landed after the next segment (the receiver saw gaps/overlaps); (3) under the rate limit the uploader copied its whole held output (up to 64 KB) every 10 ms to send a few hundred bytes — recorder thread 50 %, core 0 78 %; (4) held output was not cleared when a connection broke. Test with a throttled link: `upload_a_slow_link_finishes_the_segment_being_sent` |
| **C1.23b** ✅ | **Stop now, and notice a silent server**: `Recorder::abort_clip()` / `cmr_abort_clip()` / `pushav --abort-at` — Matter's SetTransportStatus Inactive (S:1356-1361), usable by any app: the clip ends without a last segment; the uploader's `cancel_all()` drops every queued upload and cancels those in progress (RST_STREAM CANCEL) — not losses, nothing replaced; the producer's `abort()` sends the closing manifests (DASH: static MPD; HLS: ENDLIST; Interface-1: none) naming only the unbroken run of segments KNOWN to have arrived (the recorder keeps the small set of paths that did not); none if no segment arrived; armed afterwards (Matter: the next clip takes the next session number). **Stall detection**: requests open and nothing received for `stall_ms` (5 s) → HTTP/2 PING; no ACK within 5 s of the PING actually leaving (it may wait behind a rate limit) → the connection is dead: reconnect, resend from the copies. HTTP/2 client: `ping()`, `on_ping_ack` | — | Mac: `--abort-at` over a throttled link — 3 kept, 5 cancelled, the receiver logs the CANCEL, GPAC plays the static MPD (150 frames, 0 errors); `kill -STOP` on the receiver for 12 s — detected ~9.5 s after the freeze, reconnected when it thawed, every segment present (2 as filler: 12 s exceeded the 3 MB budget); push_av_server: abort then a new clip — the closing MPD and session_2 accepted (pavs_check: 7 of 7). **P4** (2.4 GHz and 5 GHz): clips aborted at 5 s — "1 segments kept, 3 uploads cancelled", the receiver logs each CANCEL, each clip's MPD static (2.0 s); receiver frozen 15 s during continuous recording — "no answer to a PING: the connection is dead" ~10 s in, a reconnect that times out while frozen, connected after the thaw; segments 1-8 real, 9-14 filler, 15 on real, all in order. A segment may be stored while its answer is still on the way when the stop comes: unnamed, by design (only what is known). Unit tests: Mac 198 (ASan + UBSan), P4 538 |
| **C1.24b** | On the P4 *(needs Steps 35–37)*: file source, then camera; hardware AES for TLS. Lessons from the earlier port (esp-matter `camera_classic` uploader): write bodies in ~4 KB pieces and yield between them, or lwIP outruns the esp_hosted SDIO link and its fixed internal-RAM pool asserts; keep TLS/HTTP buffers small so the hardware-AES DMA pool (shared with SRTP and Matter crypto) has room. **The encoder bitrate follows the uplink** *(added 2026-12-08, from C1.23a)*: when the uplink is slower than the camera for long, dropping segments shows as grey (C1.23a at 800 kbit/s: 2 s of picture, ~8 s of grey) — lower the bitrate instead and every segment arrives, softer but continuous. The recorder reports pressure (an event when its backlog keeps growing towards the budget, and when it drains again); the app turns it into an encoder bitrate within its limits (Matter: the stream's MinBitRate/MaxBitRate from AV Stream Management), together with live view's own pacer signal on a shared encode. Filler stays the last resort, for when even the lowest bitrate does not fit **The demo's frame loop off core 0** *(from C1.23b on 2.4 GHz)*: the demo's EventLoop (FrameBus → push_frame) runs on core 0 with the recorder thread and Wi-Fi/esp-hosted; on 2.4 GHz it fell behind and dropped frames (5-12 per 5 s, 0 on 5 GHz) — with live view on the same encode this must not happen. | **1080p30 live view and 1080p30 recording upload at the same time**, from one encode; on an uplink below the camera's bitrate the recording stays continuous (lower bitrate, no grey) |
| **C1.25** | Matter *(needs Steps 39 and 41)*: Push AV Stream Transport, TLS Client Management, TLS Certificate Management; in the split: the link messages. **Where the code lives** (decided 2026-12-08): the generic library stays in `src/` (`esp32/components/cmaf_recorder`); the Matter part becomes our own component `esp32/components/matter_push_av` — the `examples/matter_push_av` adapter plus upstream camera-app's Push AV manager and transport files kept near-verbatim (their command, trigger and timing logic is what CI's `TC_PAVST_*` tests check); upstream's recorder and uploader are not copied (FFmpeg-to-files and libcurl are what our library replaces), thin adapters connect them; the shared `esp32/matter_camera` only adds the component and registers it (a few lines, agreed with Track A). Reference only: the earlier port in esp-matter `camera_classic/main/pushav` (same shape, HTTP/1.1 inside) | A controller allocates a transport and the recording arrives **TLS and time on ESP** (reference: esp-matter branch `v1.7te2_avanalysis_factory`, read 2026-12-08): TLS Certificate/Client Management on the root endpoint with the SDK's reference delegates and its `Tls::CertificateTableImpl` — the SDK generates the client key and keeps the raw key pair; Push AV gets root, client certificate, intermediates and the key through `SetTLSCerts()` (raw → DER) → map onto `tls::Identity` (our C1.19b table stays for non-SDK use and tests); Time Synchronization on the root endpoint (SetUTCTime without NTP) with a **+2 s clock lead** after SetUTCTime (certificates signed with NotBefore = now are otherwise rejected at second resolution — the recorder's UTC then runs 2 s ahead); `CONFIG_CHIP_TASK_STACK_SIZE=16384` (the TLS delegates overflow 8 KB). **Open for the split:** with the SDK on the control side the key is made there — move it over the internal link, or a custom certificate table (needs esp-matter: its integration takes the concrete `CertificateTableImpl`). |
| **C1.26** | **HLS segment encryption, AES-256-GCM** *(after the Matter work, decided 2026-12-07: controllers MAY ask for it, cameras SHALL support it, so it comes before any claim of conformance; until then C1.25 refuses a transport that asks for `HLSEncryption`)*. Generic in the library (key, IV and key URI given by the caller): IV + ciphertext + tag per segment, init segment included; `EXT-X-KEY` / `EXT-X-SESSION-KEY`; a key change at a segment boundary; GCM through PSA (Mbed TLS in `wr_base`), one call per segment. Matter's part in the app: key URI `<SchemeURI>:KID_<hex>.key`, HKDF ratchet, ratchet timing, key roll through `ModifyPushTransport`. Read: RFC 8216bis (the AES-256-GCM method: find the draft that defines it), NIST SP 800-38D, RFC 5869 | Known-answer tests; our own player decrypts with WebCrypto and plays; a wrong key or a changed byte fails the tag check; a ratchet and a key roll during a recording, checked with a fake clock |
| **C1.27** | **Timed metadata track** *(after the Matter work, decided 2026-12-07; optional feature `METADATA`)*: sample entry `urim` with a URI (any URI and any payload bytes in the library), own track with its own timeline aligned to the video; listed in HLS and DASH. Matter's part in the app: URI `urn:csa:matter:av-metadata`, `AVMetadataStruct` in TLV, only when the transport sets `MetadataEnabled`, the feature bit. Read: DASH-IF Ingest §6.6, 14496-12 (`urim`, `uri `) | `mp4_dump` and `cmaf_check` read the track back; video and metadata timelines line up; players still play the video |
| **C1.28** | **Opus track** *(needs Step 42; after the Matter work, decided 2026-12-07)*: `Opus` + `dOps` (Opus in ISOBMFF), own track, timelines of audio and video aligned; audio group in HLS, second AdaptationSet in DASH | Picture and sound in sync in Safari and dash.js |
| **C1.21** *(moved after C1.28, before C1.29 — 2026-12-08; optional)* | Pre-roll ring (the seconds BEFORE a trigger; Matter's MaxPreRollLen is a maximum — "can be included" — and the segment holding the trigger is covered by keyframe-on-trigger, C1.22): encoded frames in a fixed memory budget, whole groups of pictures dropped, start at the keyframe at or before trigger time minus pre-roll | Unit tests with a fake clock; 8 s at 4 Mbit/s ≈ 4 MB |
| **C1.29** | Motion trigger and zones (Zone Management) | A motion-triggered clip with pre-roll |
| **C1.30** | Adapter for the KVS port's `media_stream` (v1.0.0-rc1 or later, *can follow C1.24*): an encoded-frame sink (`video_sink.h`) that copies each frame and calls `push_frame`; keyframe requests → `video_capture_request_keyframe()`; holds the capture pipeline for pre-roll through its reference-counted start / stop. Lives outside the recorder; the recorder gains no dependency | A KVS example records to `push_av_server` while a viewer watches; CPU, memory and live frame rate during an upload measured next to our own stack on the same P4 |

### Two lines of work  *(two chats, one plan: this file)*

**Track A** (WebRTC core, Steps 18 →) and **Push AV** (C1.0 →) advance in parallel and meet at fixed points.

| Sync point | Track A delivers | Push AV waits there with |
|---|---|---|
| **S1** | Steps 26–27: `src/h264/` — Exp-Golomb, NAL units of an Annex-B buffer, SPS → profile, level, width, height | C1.8 |
| **S2** | Step 19: mbedTLS in the desktop and ESP builds | C1.19 |
| **S3** | Steps 30–31: frame type, frame bus, capture time | C1.20 |
| **S4** | Step 42: Opus frames | C1.28 |
| **S5** | Steps 35–37: P4 camera | C1.24 |
| **S6** | Steps 39 and 41: Matter adapter, Camera AV Stream Management | C1.25 |

Steps 26–27 depend on nothing in Steps 18–25. If Push AV reaches S1 first, Track A takes them next.
In return Push AV delivers `wr_base` (C1.0) and test clips for Steps 27 and 30 (C1.2).

**What Track A builds with Push AV in mind** (so nothing is rewritten later)
- Steps 26–27: the parser lives in `src/h264/`, knows nothing of RTP, and exposes: iterate the NAL units of a buffer; SPS → profile, constraint flags, level, width, height (cropping applied).
- Step 30: a frame is bytes + frame type + **capture time**, immutable and reference-counted. Frame type, frame bus and `MediaSource` go into a media library below `wr`, not inside it. A sink never blocks the bus. The encoder runs as long as **any** sink uses the stream — pre-roll needs frames before the first viewer.
- Steps 31–33: one keyframe request path for all sinks, rate-limited in one place.
- Step 19: mbedTLS reachable from every library, with X.509 verification and ALPN enabled.

**Rules for both chats**
1. **Folders.** Track A: `src/{stun,ice,sdp,pc,link,ws,harness,http}` and what follows (DTLS, SRTP, RTP, …), its programs and pages. Push AV: `src/{mp4,hls,dash,http2,pushav}`, its tools (`mp4_dump`, …), its pages (`web/record.html`, players), `tests/test_mp4*.cpp` and the like.
2. **Shared files** — `CMakeLists.txt`, `esp32/components/*`, `esp32/unit_tests/*`, `src/{platform,core,crypto,h264}`, the media library, `tests/test.h`, CI, the tables of this plan: change them in a commit of their own and tell the user, who tells the other chat.
3. **Commits** contain only the line's own paths (never "add everything"). Messages: `Step N: …` for Track A, `C1.N: …` for Push AV.
4. **Logs.** Track A appends to *Log* at the end of this file; Push AV appends to *Log — Push AV* below. The two never edit the same lines.
5. **Build folders.** `build/` for Track A, `build-cmaf/` for Push AV (`-DCMAF_RECORDER_ONLY=ON`; was `build-pushav/` until 2026-12-03).
6. A step that needs something the other line owns is **not** built twice: stop at the sync point and tell the user.

### Log — Push AV
*One entry per C1 step, added with each commit.*

#### Plan review — Push AV as a standalone component (2026-12-01)
- Push AV becomes a recorder component that any stack can use: frames in, CMAF over HTTP/2 + TLS out, no Matter and no WebRTC inside. Same repository, own library; a separate repository only when the API has settled and a first outside user exists.
- Learning fMP4, CMAF, HLS and DASH is a goal of its own: read a real one, write ours, play it with our own player, then with a real one.
- Espressif's `push_av_recording` (esp-webrtc, branch `feat/mpeg_dash_recording`) was read as a reference: correct box layout, but video only, one fragment per segment held twice in memory (2 MB limit, 128 frames), fixed frame durations instead of capture times, a final DASH manifest without the required `SegmentTimeline`, and an uploader that used HTTP/1.1 where the spec requires HTTP/2.
- The work runs alongside Track A with six sync points; the first is the H.264 parser (Steps 26–27).

#### C1.0 — Build split: a shared base, and Push AV on its own
- "Standalone" is a property of what a library **links**, not of where its files live. The one library `wr` became two: `wr_base` (platform layer, sockets, event loop, byte helpers, hashes — nothing about WebRTC) and `wr` (the WebRTC stack), which links `wr_base`. The recorder will link `wr_base` only.
- The rule is enforced by order, not by discipline: `cmake/pushav.cmake` is included **before** the target `wr` is defined, so a Push AV target cannot name it. `-DWR_PUSHAV_ONLY=ON` stops there and builds the Push AV line alone (`build-pushav/`); CI does this on every push.
- A static library is only an archive of object files: building it proves nothing about missing symbols. The proof that `wr_base` stands alone came from the symbol tables — the undefined symbols of `libwr_base.a` against the defined ones of `libwr.a` have nothing in common. From C1.1 a real program links against it.
- Same split on the ESP32: component `wr_base`, and `wr` with `REQUIRES wr_base` (public, so apps that ask for `wr` still see every header).
- No source file changed: 105 tests pass as before on the Mac (also `-Werror`, ASan + UBSan) and on the P4. The other three ESP apps are covered by CI only.

#### C1.1 — MP4 box reader
- An MP4 file is a row of **boxes**: size (4 bytes, big-endian, includes the 8-byte header) · four-letter type · contents. The size of one box is where the next one starts; the boxes of a file add up to its exact length.
- Some boxes contain boxes (`moov` → `trak` → `mdia` → `minf` → `stbl` → `stsd` → `avc1` → `avcC`), but **the header never says so**: a reader must know each type. Unknown types are skipped whole — that is what lets old players survive new boxes (seen: QuickTime's `©nam`, `©ART` tags). Sample entries such as `avc1` hide 78 bytes of fixed fields before their child boxes.
- Size special cases: `1` = a 64-bit size follows (boxes over 4 GB) · `0` = runs to the end of the file (a writer that does not know the length yet; top level only) · type `uuid` = 16-byte private type follows. Full boxes start with version (1 byte) + flags (3 bytes).
- Every size is untrusted: shorter than its own header, larger than what remains, larger than its parent, 64-bit values beyond the buffer (must not wrap on the 32-bit P4), nesting 40 deep — each rejected with the offset. A cut file shows as "mdat says 11019 but only 3672 remain".
- **Classic vs fragmented**, from the box list alone. Big Buck Bunny (10 s): `moov` 3.9 kB with full tables — 300 frame sizes, 2 keyframes, one frame duration for all, 194 display-order offsets (B-frames), one chunk — then one 987 kB `mdat`; those tables exist only after the last frame, so a camera cannot write this. Chrome's recording (`web/record.html`): empty tables + `mvex` ("fragments follow"), then `moof` + `mdat` describing 60 frames, then `mfra`, an optional index.
- Overhead of the boxes: 0.4 % (classic, 10 s) vs 11.4 % (Chrome, 2 s at 100 kbit/s) — a fixed cost per piece, small only when pieces are large.
- What ships: the camera never reads MP4. The reader stays for tests, `mp4_dump` and debugging uploads; the knowledge goes into the writer (C1.8–C1.10). Espressif's own `esp_muxer` writes classic MP4 only and no Opus in MP4 — checked, not a shortcut.
- 14 tests (hand-made bytes + the real Chrome file); 119 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4, the Chrome file embedded in flash.

#### C1.2 — Sample tables, and H.264 out of an MP4
- `mdat` is only frame bytes back to back: no markers, no times. Everything about a frame lives in `moov`'s sample tables, each a short header (16 bytes, `stsz` 20) plus rows: `stsz` the size of every frame · `stco` / `co64` where each **chunk** starts · `stsc` how many frames per chunk, run-length coded by first chunk · `stts` durations, run-length coded · `ctts` display offset per frame (only with B-frames; version 1 is signed) · `stss` which frames are keyframes (absent = all). The offset of a frame is its chunk's offset plus the sizes of the frames before it in that chunk.
- The tables check each other: `stts`, `ctts`, `stsc` and `stsz` must cover the same number of frames, `stss` may only name existing frames, every frame must lie inside the file. Each disagreement is an error with a message ("stts covers 4 of 5 samples").
- H.264 in MP4 (14496-15): SPS and PPS go **once** into `avcC` (with profile, level and the NAL length size), not into the frames; each frame is one sample of NAL units with a 4-byte length instead of the start code `00 00 00 01`. Frame 1 of the test clip: `[58][SEI][4301][IDR]` = 4367 bytes, exactly its `stsz` entry. The codec string browsers ask for comes from `avcC`: `avc1.42000B` = Baseline, level 1.1.
- `mp4_extract` prints the per-frame table and writes Annex B (SPS + PPS before every keyframe, start codes back). The clip — `tests/data/classic_small.mp4`, 2 s of Big Buck Bunny (© Blender Foundation, CC BY 3.0), 224×128, 15 fps, GOP 15, made with `avconvert` — decodes 30/30 frames in Chrome's WebCodecs decoder.
- Why a camera cannot write this layout: `stsz`, `stts` and `stss` need every frame, so `moov` can only be written at the end; a power cut or a broken upload loses the whole file. Fragments (C1.3) fix exactly this.
- The test data list moved to `cmake/pushav_sources.cmake` (one list for desktop, ESP component and P4 tests); the P4 test app generates its table of embedded files from it, so later Push AV steps do not edit shared files.
- 8 tests (hand-made tables with `co64`, two chunks and signed `ctts`; broken tables; the real clip; Chrome's empty tables); 127 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4. The P4 test app is at 94 % of its 1 MB partition.

#### C1.3 — Fragments
- A fragmented MP4 writes `moov` once with **empty** tables plus `mvex` ("fragments follow"), then pieces that describe themselves: `moof` (the index of this piece) + `mdat` (its frames). A lost or cut piece costs that piece, not the file — what a camera needs.
- Inside `moof`: `mfhd` sequence number (counts up; a gap = a lost fragment) · per track a `traf` with `tfhd` (track, where offsets count from, defaults), `tfdt` (decode time of the first frame: where the piece sits on the timeline, so a player can join mid-stream) and `trun` (one row per frame; its flags choose the columns).
- Every per-frame value is looked up **trun row → trun header (first frame's flags only) → tfhd → trex**. Chrome: durations and sizes per row, frame 1's flags in the `trun` header (`02000000`: depends on nothing, a keyframe), all others from the `tfhd` default (`01010000`: depends on others, not a keyframe). One default instead of 60 copies — how our writer will keep fragments small.
- Sample flags are 32 bits; the one players act on is bit 16, *is_non_sync*. Data offsets: `default-base-is-moof` → counted from the `moof`'s first byte. Chrome's 584 + 752 = 1336 = the first byte after the `mdat` header.
- Chrome writes **capture times** (1180, 998, 1000, 999 … ticks at 30000/s), not a fixed frame rate: 60 frames, 2.005 s. Our recorder will do the same (S3: capture time on the frame bus).
- `mp4_extract` now reads both layouts and prints a timeline per fragment: start (`tfdt`), duration, frames, bytes, keyframe first, continues or gap — the questions every Push AV segment must answer. The 60 extracted Chrome frames decode 60/60 in WebCodecs.
- Checked: sequence numbers going back, `trun` rows not matching the count, frames outside every `mdat` (offset too far or pointing into the `moof`), unknown track, missing `trex`, "4 billion frames of the default size", a `tfhd` shorter than its flags; the Chrome file cut at 956 lengths fails cleanly under ASan.
- 6 tests; 133 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4. The P4 test app reached 97 % of its 1 MB partition — enlarged in a separate shared commit.

#### C1.4 — Media Source by hand
- With Media Source Extensions the page, not the `<video>`, fetches the bytes: `MediaSource` → `addSourceBuffer('video/mp4; codecs="avc1.42C015"')` → `appendBuffer(init)` → `appendBuffer(segment)` … Every web player of HLS or DASH is this loop plus a list of URLs.
- `mp4_split` cuts a fragmented MP4 into `init.mp4` (`ftyp` + `moov`) and one `seg_N.m4s` per `moof` + `mdat`, rewriting nothing: the file already is a row of independent pieces. Push AV uploads the same pieces (`track.init`, `segment_1001.m4s`).
- Chrome starts a fragment at every keyframe: `record.html?key=1000` gives one fragment per second (`tests/data/chrome_6_fragments.mp4`). Its `tfdt` values sit 0.2–0.5 ms after the previous fragment's end; the browser closes such gaps (one buffered range).
- Experiments in `web/mse.html`, prediction first: the init segment gives picture size and codec but buffers nothing · a media segment **without init** is a fatal error (the MediaSource closes) · segments in **reverse order** play correctly, each lands at its `tfdt` · a **missing** segment leaves two buffered ranges and playback freezes before the hole — no error, the browser cannot tell lost from late · in mode `"sequence"` the browser ignores `tfdt` and places pieces in arrival order · joining mid-stream works from any segment that starts with a keyframe · the codec string is only the "can you play this?" question; the decoder is set up from `avcC`.
- Two predictions were wrong and are corrected in the page: metadata is known shortly *after* the init append finishes (event `loadedmetadata`), and sequence mode puts the first segment at 0, not at its own time.
- For the recorder: `tfdt` decides where a segment plays (a wrong one is a silent bug), every segment must start with a keyframe, init must arrive first, and a failed upload is a visible freeze — retried, or declared in the playlist (C1.6, C1.7, C1.23).
- 1 test (6 fragments, exactly one keyframe each, at the start); 134 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4.

#### C1.5 — The CMAF rules
- CMAF (ISO/IEC 23000-19) is **not a new format**: no new boxes, only rules on fragmented MP4 so that one set of segment files serves both HLS and DASH — why Matter asks for it. Its names: **header** = `ftyp` + `moov` (the init segment) · **chunk** = one `moof` + `mdat` · **fragment** = one or more chunks, first frame a keyframe · **segment** = one or more fragments behind one URL · **track** = header + segments of ONE track.
- The rules, each making a segment usable alone by any player: one track per file · `ftyp` brand `cmfc` · no samples in `moov`, `mvex` + `trex` · one `traf` per `moof`, `tfhd` default-base-is-moof and no absolute offset · always a `tfdt` · exactly one `trun` with a data offset · the `mdat` follows its `moof` and holds exactly its frames · every fragment starts with a keyframe · decode times continue exactly.
- `cmaf_check` (library `src/mp4/cmaf.h`, so it runs in the tests and on the P4) prints one line per rule: ok / FAIL with offset and values / note. Several files are glued and read as one MP4 — that this works is itself the idea of CMAF. A `moof` starting with a P frame after a fragment is counted as a chunk, not an error.
- Real streams: a public DASH stream (Akamai, Big Buck Bunny; header + first segment kept as test data, with `styp` and `sidx`) follows every structure rule and only lacks the brand (`iso5 dash msix avc1`). Chrome's recording lacks the brand too and breaks continuity at all 5 joins ("tfdt 30969, but the previous one ended at 30963: a gap of 6 ticks = 0.200 ms"). Browsers hide that (C1.4) — **"it plays" is not "it is correct"**.
- For the writer (C1.8–C1.10): the rules above are its requirements; each `tfdt` = the previous `tfdt` + the sum of the real frame durations, so the two cannot disagree; `cmaf_check` is the conformance test until a Matter server reads an upload.
- Not checked yet: segment duration against the keyframe interval and Push AV's limits (C1.10), media-profile rules (need the SPS parser, S1), audio (C1.13; C1.28 since the 2026-12-07 reorder).
- Reader fix found by the tests: an empty second `trun` was refused. The hand-made box builders moved to `tests/mp4_build.h`, with a real `stsd` / `avc1` / `avcC`.
- 6 tests (a clean track; nine files breaking one rule each, each named; gap and overlap of one tick; chunks; the two real streams); 140 in the full suite on the Mac (`-Werror`, ASan + UBSan; the glued stream cut at 1242 lengths without a crash) and on the P4.

#### C1.6 — HLS, reading
- HLS (RFC 8216) is two kinds of text file on top of CMAF. **Master playlist**: one `#EXT-X-STREAM-INF` + URL per version (bitrate, size, `CODECS`), `#EXT-X-MEDIA` for separate audio. **Media playlist**: `#EXT-X-MAP` (the init segment), then `#EXTINF:<seconds>` + URL per segment, `#EXT-X-TARGETDURATION`, `#EXT-X-MEDIA-SEQUENCE`, and `#EXT-X-ENDLIST` when finished — without it the stream is live and the player fetches the playlist again.
- A playlist holds **no timestamps**: a segment's place is the sum of the `EXTINF` values before it, and the `tfdt` inside must agree. Apple's public fMP4 example says 0 s in the playlist and 10 s in `tfdt`; the player reads the first `tfdt` and sets `timestampOffset` (−10 s), the same for audio and video.
- Read from that stream with our own tools: one file per version addressed by `#EXT-X-BYTERANGE`; the init range is a CMAF header (719 bytes, brands `mp41 mp42 isom hlsf`); one 6 s segment = three 2 s fragments; High profile with B-frames (decode and display times differ, a one-frame shift at the start), AUD + SEI in every frame; one default duration for all frames (encoded offline) where Chrome writes capture times. `cmaf_check`: structure and continuity hold; no `cmfc` brand and two `trun` per `traf` (why two, the file does not say).
- `web/hls.html`, our own player in ~200 lines: master → pick the lowest version the browser can decode (24 listed, 8 playable in Chrome: the rest are AC-3) → media playlists → init + segments by `Range` requests → two SourceBuffers (video, audio) → 12 s ahead of the playback position. Found on the way: every SourceBuffer must be created before the first append. The browser decodes; the page only decides what to fetch, when, and where it goes. Left out: switching versions, live reload, discontinuities, seeking.
- `src/hls/playlist.*` reads both playlist kinds (attribute lists with quoted commas, byte ranges with and without offset, `DISCONTINUITY`, `GAP`), errors with the line number; `hls_dump` prints what a player learns, including the start times that are not in the file. The camera never parses HLS: this reader is how the tests will check the writer (C1.11).
- For the recorder: every `EXTINF` equals the real segment duration, `TARGETDURATION` ≥ every `EXTINF` (rounded), `ENDLIST` exactly when the clip ends; the segment duration is a multiple of the keyframe interval (Apple: 6 s over a 2 s GOP).
- `mp4_extract` fixed for timelines that do not start at 0. To check before product use: the P4 test app grew ~147 kB in this step (floating-point text conversion suspected, not measured).
- 5 tests (playlists written by hand in the shape of Apple's stream and of a Push AV upload); 145 in the full suite on the Mac (`-Werror`, ASan + UBSan; real playlists cut at 742 lengths without a crash) and on the P4.

#### C1.7 — DASH, reading
- A DASH manifest (MPD, ISO/IEC 23009-1) is XML with four levels: **MPD** (`static` = finished, `dynamic` = live) → **Period** → **AdaptationSet** (one kind of content: video, audio) → **Representation** (one version; `mimeType` + `codecs` is exactly the string for `addSourceBuffer`). HLS's `STREAM-INF` is a Representation, `EXT-X-MAP` is `initialization=`, `ENDLIST` is `type="static"`.
- Unlike HLS it does not list segments: a **SegmentTemplate** gives a rule and the player computes. URLs: `$RepresentationID$`, `$Number$` (also `%05d`), `$Time$`, `$Bandwidth$`. Times, two ways: a fixed `duration` / `timescale` (Akamai's public stream: 120/30 = 4 s, 634.566 s → 159 segments — the server has 159 and answers 404 for 160; its audio uses 192512/48000 = 4.0107 s, whole AAC frames), or a **SegmentTimeline** of `<S t= d= r=>` with the real durations.
- A camera needs the timeline: its segments run keyframe to keyframe with capture times. Matter requires it for a finished recording.
- `mp4_split` now also writes `pieces.m3u8` and `pieces.mpd` for Chrome's recording — the same six segments said twice. HLS holds durations only, so Chrome's small gaps vanish in the sum (segment 5 at 4.064 s); DASH states every start (`<S t="30969" …>`, 4.066 s = the `tfdt`). Players place by `tfdt`, so both play; a gap-free writer makes both lists agree with the media.
- `src/dash/xml.*`: elements, attributes, text, comments, entities; refuses `<!DOCTYPE>`, CDATA, deep nesting. `src/dash/mpd.*`: the levels, template inheritance (Period → set → Representation), ISO 8601 durations (unit order enforced), segment lists for both forms, `r="-1"`, `presentationTimeOffset`; an untrusted repeat count is bounded. `dash_dump` prints the computed list.
- `web/dash.html`, our own player: manifest → one Representation per set → computed URLs and times → the MSE loop; plays the public stream (video + audio) and our pieces through the timeline. `web/hls.html` plays the same pieces from `pieces.m3u8`.
- Not done: no third-party player (dash.js, Safari) has been run against these streams yet — to do with the writer's output (C1.11, C1.12, C1.14). Not read: live manifests, `SegmentList`, `SegmentBase`.
- 10 tests (XML, durations, templates, the fixed form in the public stream's shape, timelines with repeats, gaps, offsets and open ends, rejected manifests); 155 in the full suite on the Mac (`-Werror`, ASan + UBSan; manifests cut at 561 lengths without a crash) and on the P4.
- **The reading phase (C1.1–C1.7) is complete.** Next: the writer, starting with the init segment (C1.8, needs S1 for the SPS).

#### C1.8 — Box writer and init segment
- The first product code of the line: `write_init_segment()` turns the encoder's SPS and PPS, the picture size and the clock into `ftyp` + `moov` — what the camera uploads first (`track.init`).
- A box's size comes before its contents, so a writer leaves a placeholder and patches it when the box closes (`BoxWriter`; C++ scopes close the boxes, so the code is indented like the tree).
- Of the 647 bytes for Chrome's 320×240 recording about 40 carry information: the clock (`mdhd` timescale, 4 bytes), width and height (`tkhd` as 16.16 fixed point, `avc1` as 16-bit), SPS and PPS copied into `avcC` with profile, constraint flags and level taken from SPS bytes 1–3. The rest is fixed structure: identity matrix, language `und`, `vmhd`, `dref`, the four empty tables, `trex`.
- Brands `iso6` + `cmfc`: the first header we have seen that passes `cmaf_check`'s brand rule. Chrome's own header is 751 bytes: version-1 boxes (64-bit times) and three optional boxes (`pasp`, `btrt`, `colr`); the `avcC` is the same 40 bytes.
- Proof, each stricter: our reader returns what went in · `cmaf_check` 0 failures · our header in front of **Chrome's fragments** reads back the same 180 frames (offsets moved by the 104 bytes the headers differ) · Chrome plays those segments against our init segment (`web/mse.html`, in order and reversed). Tool: `mp4_init`.
- Decided against waiting for S1: width and height are parameters until Track A's SPS parser exists; High profile is refused with a message (its `avcC` needs chroma format and bit depths from inside the SPS). Baseline (the P4 encoder) and Main work. Default timescale 90000, to use capture timestamps as they are.
- 5 tests; 160 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4.

#### C1.9 — Media segment: moof + mdat
- With C1.8 every box of the file is now ours; only the picture data is the encoder's. Per frame the recorder reads very little: it cuts at start codes, looks at one header byte per NAL unit (type 7 / 8 → kept for `avcC` and left out of the sample, 5 → keyframe), counts bytes, and puts a 4-byte length where the start code was (`split_annex_b`, `annex_b_to_sample`). The compressed picture passes through untouched.
- Times are **not** in the frames: the capture time arrives alongside each frame (S3, the frame bus). A raw `.h264` file has none, so `mp4_mux` takes `fps` and invents them.
- `FragmentWriter`: frames in with their decode times, `finish(sequence, end_time)` writes `moof` (`mfhd`, `tfhd`, `tfdt` v1, `trun`) + `mdat`. Three rules built in: (1) a frame lasts until the next one, the last until `end_time` — the time of the frame after the fragment, which is also the next `tfdt`, so the timeline has no gaps by construction; (2) one default instead of a column: keyframe + P frames gives Chrome's own `tfhd 0x020020` / `trun 0x305`, equal durations move into `tfhd` (`0x020028` / `0x205`), a keyframe in the middle forces a flags column; (3) the data offset (`moof` size + 8) is patched after the `moof` is written.
- `mp4_mux clip.h264 224 128 15 ours.mp4`: the first file made only by our code — 643-byte init segment (SPS and PPS taken out of the stream), a fragment per keyframe, boxes 2.6 % of the file. `cmaf_check`: every rule holds. It plays in Chrome directly and through `web/mse.html`, `web/hls.html` and `web/dash.html` (pieces from `mp4_split`).
- Chrome's 6-fragment recording rewritten (its frames, its capture times, our boxes): the same 180 frames byte for byte, **0 CMAF failures against Chrome's 2**, continuity at all 5 joins, and smaller.
- Broken on purpose: a data offset one byte too far → our reader: "frame 15 lies outside every mdat", Chrome: metadata loads, then `PIPELINE_ERROR_DECODE` · `tfdt` removed from the second fragment → Chrome still plays it as a whole file, but as segments through Media Source it is an append error: why CMAF demands `tfdt`.
- Left for later: `styp` (C1.10, where segment and chunk differ), B-frames (no composition-offset column; the P4 encoder is Baseline), QuickTime not tried. `mp4_mux` tells frames apart by "a slice ends a frame" (one slice per frame); the camera path gets whole frames from the encoder.
- 6 tests; 166 in the full suite on the Mac (`-Werror`, ASan + UBSan; the `.h264` input cut at 379 lengths without a crash) and on the P4.

#### C1.10 — Segmenter and chunks
- C1.9 wraps a group of frames; C1.10 decides which frames form a group. Input: the encoder's (compressed) frames with capture times. Output: the files of a Push AV upload, `video.init` and `segment_1001.m4s`, … (`mp4_segment`).
- From the spec (`PushAVStreamTransport.adoc`, CMAFContainerOptionsStruct): `SegmentDuration` in ms, 500–65500, a multiple of the keyframe interval, 4000 recommended · `ChunkDuration` in ms, at most half the segment, 0 = none; 1/2, 1/4, 1/8 recommended; "each chunk results in an additional 144 bytes of overhead".
- A **segment** is one file, one URL; it starts with a keyframe, so it ends only where the next keyframe begins: a keyframe arrives and the segment is `SegmentDuration` old. A **chunk** is a smaller `moof` + `mdat` *inside* that file and needs no keyframe. A chunk is never a file of its own.
- Why chunks: a `moof` precedes its `mdat` and lists every frame's size, so nothing of it can be sent before its last frame is in. Chrome's clip, 2 s segments: first bytes of a segment after 2.0 s without chunks, 0.5 s with 500 ms chunks; video held at once 17782 → 6020 bytes. Without chunks a whole segment sits in memory (4 s at 4 Mbit/s = 2 MB).
- A chunk costs exactly **100 bytes** (`moof` 8 + `mfhd` 16 + `traf` 8 + `tfhd` 20 + `tfdt` 20 + `trun` header 20 + `mdat` header 8), under the spec's 144.
- `Segmenter` hands every byte to a `SegmentSink` as it is made (`on_segment_start`, `on_bytes`, `on_segment_end`); each byte once, per chunk or per segment, never both. `SegmentInfo.duration` (ticks, exact: next start − this start) is not stored in the segment: it goes to `#EXTINF`, `<S d=>` and the `X-EXTINF-duration` upload header, and is known only when the segment ends.
- Two decisions of ours: a keyframe up to 5 % early still ends the segment (cameras count frames: at 30.03 fps the fourth keyframe comes at 3.996 s, and a 4 s segment would otherwise run to 8 s) · no chunk boundary in the last half chunk before the segment is due (no chunk of a few frames). A keyframe interval the segment is not a multiple of makes the segment run to the next keyframe; it is never cut inside a GOP.
- `styp` at each segment start, brands `msdh` + `cmfs` — from memory of the CMAF spec, not yet checked by an outside tool; a switch in the config. Open for C1.15: with chunks the upload starts before the duration is known — is `X-EXTINF-duration` accepted as an HTTP/2 trailer?
- `cmaf_check` passes on chunked and unchunked output; both hold the same frames; `web/mse.html` plays the chunked segments. 7 tests with a made-up camera and clock; 173 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4.

#### C1.11, first half — HLS playlists for a finished recording
- C1.10 made the media files; C1.11 adds the two text files that describe them and the folder layout, so a player needs one URL. The spec ("HLS Upload Deviations") fixes names and order: (1) `session_N/index.m3u8`, the multivariant playlist, first · (2) `session_N/<track>/index.m3u8`, the initial media playlist: SHALL contain `#EXT-X-PLAYLIST-TYPE:EVENT`, SHALL NOT contain `ENDLIST`, `EXTINF` or segment lines · (3) `<track>/<track>.init` · (4) the segments, each with the HTTP header `X-EXTINF-duration` · (5) the media playlist again, complete, `#EXT-X-ENDLIST` as its last line. Between 2 and 5 the *server* appends the two lines per segment from that header, and it counts `EXT-X-STREAM-INF` / `EXT-X-MEDIA` lines to know how many tracks will come.
- Both files are called `index.m3u8`: the multivariant one in the session folder lists streams (bandwidth, codecs, size) and points to `video/index.m3u8`; the media one in the track folder lists `video.init` and the segments, all relative to itself.
- `MediaPlaylistWriter` (`initial()`, `growing()`, `final()`) is filled from the segmenter's `on_segment_end`: number → the URI, duration → `#EXTINF`. `format_duration()` writes ticks as `4.00000` with integer arithmetic only (5 decimals as in the spec's example; within 5 µs at 90 kHz) and serves both `#EXTINF` and `X-EXTINF-duration`, so they cannot disagree. The type stays `EVENT` when `ENDLIST` is added. A segment longer than the target duration is flagged and the playlist states the larger value. URIs with spaces, quotes or line breaks are refused.
- `mp4_segment` writes the session tree; it matches the spec's example list. The sum of the `EXTINF` values before a segment equals its `tfdt` within the rounding (tested at 30.03 fps).
- **Safari plays `session_1/index.m3u8`** — the first player not written by us to accept our output; `web/hls.html` plays it from the multivariant playlist too.
- Second half below.
- 6 tests, each playlist compared with its exact text and read back by the C1.6 parser; 179 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4.

#### C1.11, second half — a playlist that grows while it is played
- No library change: `growing()` already wrote the live form. This half built the proof that players can follow it.
- `mp4_segment … <live_seconds>` replays a `.h264` file as if it were a camera: the clip is looped with timestamps that keep counting, each frame reaches the segmenter at its own time on the wall clock, and the media playlist gains two lines after each segment, `ENDLIST` at the end. Simulated: the source (even frame times, no jitter) and who updates the playlist (the tool; in Push AV the server, from `X-EXTINF-duration`).
- `web/hls.html` re-fetches a playlist without `ENDLIST` every half target duration (RFC 8216 §6.3.4), appends what was added at its end, and ends the stream when `ENDLIST` appears; playlists are fetched with `cache: 'no-store'`.
- Our player joined a 16 s replay with one segment listed, followed it through 8 segments (13 playlist fetches) and stopped at `ENDLIST` with no stall. **Safari plays the growing playlist too**, and stops when it ends.
- The three states of a media playlist: initial (header only) → growing (segments so far) → complete (all, then `ENDLIST`); each is the previous with lines added at its end — what `EVENT` promises. The `ENDLIST` *appearing* while a player follows is a different case from opening a finished playlist: the player must stop polling and end the stream, or it waits forever.
- For the recorder and the server: a segment is listed only once complete (its file exists earlier); a changing playlist is replaced in one step (write beside, rename), or a player can read half of it; live playlists must not be cached; a player polls about once per second per viewer with 2 s segments.
- 179 tests unchanged on the Mac and the P4; the replay mode runs clean under ASan + UBSan.

#### C1.11 follow-up — generic first, Matter as a layer
- Rule for the whole line (decided 2026-12-03): the format writers (`src/mp4`, `src/hls`, `src/dash`) are generic — every choice a protocol may fix is a setting with the standard default. Matter's choices live in a separate layer (C1.15, `src/pushav/`). Matter's spec and server are one receiver to test against, not the design target.
- Found and fixed: `#EXT-X-PLAYLIST-TYPE:EVENT` was hard-coded, and segment numbers defaulted to Matter's 1001. Now `MediaPlaylistConfig` has `type` (initial and growing) and `final_type`, each none / `EVENT` / `VOD`; `media_sequence` defaults to 0 (RFC 8216) and `SegmenterConfig::first_segment` to 1. `mp4_segment` sets Matter's values explicitly; its output is byte for byte unchanged.
- Why the final type is a separate setting: the Matter reference server (`push_av_server/src/validation.py`, HLS checks added 2026-04-13) requires **no** playlist type in the initial playlist and `#EXT-X-PLAYLIST-TYPE:VOD` in the final one. That is the spec's text of 2025-12-08; the spec changed on 2026-02-18 ("Fix incorrect usage of PLAYLIST type VOD") to `EVENT` throughout. The reference server still checks the old rule — with the current spec our playlists would be rejected there in strict mode. Both combinations are now one setting away; the Matter layer will choose.
- Also from reading that server: it checks **paths, order and a few playlist lines only** — no media bytes, no MPD content beyond `@type`. Passing it proves the upload sequence, not the media.
- 1 test (the three playlist types); 180 in the full suite on the Mac (`-Werror`, ASan + UBSan) and on the P4.

#### Rename — the library is the CMAF recorder
- Decided 2026-12-03: Matter's rules are an example that *uses* the component, not part of it (`examples/matter_push_av/`, C1.15). With Matter out, "Push AV" — Matter's name — no longer describes the library, so `wr_pushav` became **`cmaf_recorder`**: fragmented MP4 / CMAF, HLS, DASH and (later) their upload, for any stack and any receiver.
- Renamed: library and ESP-IDF component `cmaf_recorder`, `cmake/cmaf_recorder.cmake` and `cmake/cmaf_recorder_sources.cmake`, option `-DCMAF_RECORDER_ONLY=ON`, build folder `build-cmaf/`, test program `tests_cmaf`, CI job `cmaf-recorder-alone`. The track keeps its name (C1 "Push AV") and its commit prefix (`C1.N`). Older log entries keep the names they were written with.
- A shared change (top-level CMake, CI, ESP components, P4 test app), so one commit of its own.

#### C1.12 — DASH, writing
- The writer half of the recorder is complete: init segment, fragments, segments and chunks, HLS playlists, DASH manifests — generic, every protocol choice a setting. One set of segment files, two descriptions (`mp4_segment` writes `index.m3u8` and `index.mpd` side by side).
- `MpdWriter` (`src/dash/mpd_writer.*`): type `static` (finished, length known) or `dynamic` (live, anchored to the wall clock), and times as one nominal `@duration` (the player computes) or a `SegmentTimeline` (every start and duration; `t` only first and after a gap, `r` = how many MORE). Wall-clock times are inputs (UTC ms); dates are written with integer arithmetic (civil_from_days), the same on every platform. On a device a dynamic MPD needs a synchronised clock first.
- What a live MPD needs, settled by research (DASH-IF IOP / timing model, dash.js 5.3.0 source) before writing: `availabilityStartTime`, `publishTime`, `minimumUpdatePeriod` (without it dash.js never refetches and never sees the end), `Period id` + `start` (dash.js rejects a dynamic MPD without `Period@start`), `UTCTiming`. A segment k counts as available at `AST + k × D`; since segments end at keyframes, `mp4_segment` sets AST one segment after the first frame — no player asks for an unwritten segment, at one segment more latency.
- Two fixes in earlier code, found by that research: the MPD reader looked for `segmentStartsWithSAP`, which DASH does not have (the attribute is `startWithSAP`; our test fixture used the same invented name, which hid it) · the segmenter measured each segment from the previous cut, so overshoots added up (half a segment after five with a 1.5 s GOP under 4 s; 3.6 s after an hour at 30.03 fps). It now cuts on a grid, `first start + k × D`: a segment starts at most the 5 % allowance before its grid point and less than one keyframe interval after it.
- Players: **dash.js 5.3.0** (pinned, `web/dashjs.html`) plays the static manifest to the end and **follows a live recording** — joins the dynamic MPD mid-way, refetches, switches at `DYNAMIC_TO_STATIC`, ends, no error. At the switch it fetches one segment twice (it looks the next segment up by time, and the nominal start 26.000 s became the real 26.067 s): one extra download, no glitch, dash.js's doing. Our `web/dash.html` plays the static manifest.
- An independent review (three lenses, every finding verified by reproducing it) found 7 real defects in the new code, all fixed: a static nominal MPD whose total length made a player expect one segment too many (29.97 fps; rounding alone) — the total now makes the count exact, and the nominal form is refused when segments sit more than half a duration from their slots · a dynamic MPD could be written that never updates and never ends — now refused · no `UTCTiming` in the live MPD — now `http-head` on `index.mpd` (dash.js resolves it against the MPD and reads the server's `Date`) · division by zero for a timescale too coarse to count a segment · the reader missed `startWithSAP` on a Representation and let `subsegmentStartsWithSAP` override it · and the one inherent limit: **segment numbers cannot skip** (HLS and Matter's server need them consecutive), so when a segment spans two grid slots — a missed keyframe with GOP = segment, or a GOP longer than a segment — every later number is one behind its slot and a live nominal MPD points at the wrong segments. `SegmentInfo::slot` and `Segmenter::slots_skipped()` now make it visible; `mp4_segment` warns. A timeline cannot go wrong this way. (With GOP shorter than a segment a missed keyframe is absorbed by the grid.)
- 13 tests (writer, grid, slots, reader); 193 in the full suite on the Mac (`-Werror`, ASan + UBSan; manifests cut at 165 lengths without a crash) and on the P4.
- Next: switch to Track A (Steps 18–22) as planned; Push AV resumes with C1.15 (the Matter example) and HTTP/2.

#### Plan update — the spec as final, optional parts after Matter (2026-12-06/07)
- Decided: whatever the Push AV spec text contains counts as final, provisional and in-progress parts included. The "What the spec fixes" table now spells out metadata (`urim`, `urn:csa:matter:av-metadata`, `AVMetadataStruct` in TLV) and end-to-end encryption (HLS only, AES-256-GCM per segment including the init segment, key URI from the KID, HKDF ratchet).
- Optional first, then compliance: metadata is an optional feature (`METADATA`, "P, O"); encryption is optional for the controller to ask for but the camera SHALL support it. Neither is needed for a working Matter example, so both moved after Matter: HLS encryption C1.26, metadata C1.27; Opus (needs Step 42) followed, C1.28; motion zones C1.29, KVS adapter C1.30. C1.15–C1.25 kept their numbers, since Track A refers to them; C1.13–C1.14 stay unused.
- C1.24 stays as written and does not wait for Camera AV Stream Management (Step 41).

#### C1.15a — picture size, scanner and High profile from the SPS
- The SPS is the single source of truth for *what* the picture is. Only bytes 1–3 sit at fixed places (profile, constraint flags, level: the `avc1.PPCCLL` codec string); everything after is Exp-Golomb, with `03` bytes inserted after every `00 00` that must be removed first (`unescape_rbsp`). `mp4::read_sps()` hands the unit to Track A's parser in `wr_base`.
- Picture size = macroblocks minus cropping, and the crop unit depends on the colour format: 1080 rows are 68 × 16 = 1088 less 8, written as 4 units of 2 rows in 4:2:0 but 8 units of 1 row in 4:2:2. Reading "the crop value" by hand gets one of them wrong.
- `avcC` repeats parts of the SPS so a player can decide "can I decode this?" without an H.264 parser. Profiles 100, 110, 122 and 144 add four bytes: chroma format and the two bit depths (`fd f8 f8 00` = 4:2:0 8-bit, `fe fa fa 00` = 4:2:2 10-bit). Old writers leave them out, so the reader accepts their absence.
- A value the data already contains should not be a parameter. Since C1.8 our tests told the writer "640x360" for an SPS that says 1280x720, and every one of those init segments contradicted its own stream. `write_init_segment()` now reads the size itself; a given size is only a check ("picture size 640x360 given, but the SPS says 1280x720").
- A value in the stream can be a hint only: the P4 encoder's SPS says 30 fps while its camera delivers 25. The file tools use the VUI rate by default (`--fps` overrides it, and is required when there is none, as in `classic_small`); the recorder never uses it — its frame times are capture times.
- One scanner: `mp4::split_annex_b()` is now a wrapper around `h264::split_annex_b()` (the two were shown equal on 200,000 random buffers). Proven unchanged: `mp4_mux` on four clips (the P4's `camera_1080p.h264` among them) and `mp4_segment` on two give byte-identical files. New command lines: `mp4_mux <in.h264> <out.mp4> [--fps N]`, `mp4_segment <in.h264> <session_dir> [segment_ms] [chunk_ms] [live_seconds] [--fps N]`.
- Not handled yet: B-frames (decode order ≠ display order needs composition offsets in `trun`). The test clip made with x264 uses `-bf 0`; the P4 and WebRTC encoders do not use B-frames.
- 2 new tests, 90 for the recorder on the Mac (`-Werror`, ASan + UBSan); both High clips pass `cmaf_check`, and `ffprobe` (High / High 4:2:2, yuv420p / yuv422p10le) and `ffmpeg` agree. 430 tests, 0 failed on the P4.


#### C1.15b — the standard upload sequences: DASH-IF Live Media Ingest
- Decided (2026-12-07): the standard part and Matter's part stay apart. `src/ingest/` follows DASH-IF Live Media Ingest v1.2 and is tested with standard tools and receivers; Matter (C1.15e) is only settings on top and is tested against `push_av_server` alone. Matter deviates from DASH-IF in four places: HTTP/2 (DASH-IF: HTTP/1.1), no MPD in Interface-1, its own names (`session_N/<track>/segment_1001.m4s`), and HLS playlists only at the start and the end plus an `X-EXTINF-duration` header (DASH-IF §7.3.4: segment, then playlist, every time).
- Two interfaces: Interface-1 sends the media only (a CMAF header per track, one CMAF segment per request, optionally an MPD first that names the tracks); Interface-2 sends what a player needs too (HLS playlists or a DASH MPD), so a plain web server can serve the result. `IngestSession` turns "track started / segment complete / recording ended" into those requests, in order, to an `UploadSink` — a folder now, HTTP/2 later.
- A file goes out only after every file it names (DASH-IF's "segment, then playlist", one step further): with two HLS tracks the multivariant playlist waits for both media playlists. Manifests either follow every segment (always describing what exists) or come only at the start and the end (`start_and_end`, Matter's shape — the opening ones then name files that follow).
- Names are templates, as in a DASH `SegmentTemplate`; DASH-IF requires `$RepresentationID$` in header and segment names. The review found that checking a template with a sample id is not enough: a track called `master` turned its media playlist into `master.m3u8`, over the multivariant playlist. Names are now checked with the real ids (equal names, a header that looks like a segment, two segment patterns that can meet).
- Segments end at keyframes. A live MPD with one nominal duration and an HLS `#EXT-X-TARGETDURATION` (RFC 8216: must not change) are promises made before the segments exist; a keyframe interval that does not divide `SegmentDuration`, or a late keyframe, breaks them. A stated keyframe interval is checked up front; manifests sent after every segment always describe the real segments; what can no longer be taken back is reported in `problems()`.
- The sink can refuse an upload; the session then stops and returns that error from the call that caused it (an HTTP sender needs that). `on_segment` gets the track id and timescale — what a protocol needs for a per-segment header.
- The receiver's view: `cmaf_ingest` writes `uploads.txt` (every request), the bodies, and `tree/` (each path's last upload, as a receiver keeps it). The HLS tree decodes in ffmpeg and the DASH tree in GPAC, 250 of 250 frames (the Homebrew ffmpeg has no DASH reader; GPAC 26.07 installed for this, with Colima/Docker and Go for the next steps).
- An independent review (three lenses, every finding reproduced) confirmed 7 problems, all fixed with a test each: the name collisions, the broken manifest promises, segment settings checked against 90 kHz instead of the track's clock, manifests uploaded before what they name, `$$` documented but never usable, no way for a sink to fail, `on_segment` without track or clock.
- 11 tests, 101 for the recorder on the Mac (`-Werror`, ASan + UBSan); 441 on the P4.

#### C1.15c — segments as DASH-IF asks: prft, btrt, lmsg, cmfl, avc3, the epoch
- Researched before coding (the ISO texts are paywalled; DASH-IF's own text, ffmpeg, GPAC, dash.js, livesim2 read instead): `prft` is the one SHALL ("all segments SHALL include a prft box"); `btrt`, `lmsg`, `cmfl`, `avc3` and the epoch anchor are SHOULDs, the epoch one meant for several encoders kept in step. The Matter spec names none of them.
- `prft` (ProducerReferenceTimeBox) pairs a media time with the wall-clock time it was captured, as NTP: 32 bits of seconds since 1900, 32 bits of fraction — 1970 is 2208988800 s later. One before every `moof` (the box refers to the moof after it), version 1 (an epoch media time needs 64 bits), flags 24 = "captured", the only meaning players (dash.js) read besides "encoder". The wall-clock time of every frame comes from ONE pair given to `start()`, so the times never jump; on the P4 that pair needs SNTP. A 64-bit trap: 1.6·10¹⁴ ticks × 10⁶ overflows — seconds and rest are converted apart.
- `lmsg` ("no more segments") must sit in the last segment's `styp` — written when that segment STARTED, before anyone knew. livesim2 reads only the first `styp`, so a later chunk's cannot carry it. The way out: every offset in a segment counts from its own `moof` (default-base-is-moof), so the bytes in front may grow; the ingest session still holds the whole last segment at `finish()` and inserts the brand (4 bytes). Streaming a chunked segment while it is recorded (C1.20) will need its own answer.
- `cmfl`: our chunks after the first start with P frames, so they are CMAF chunks, not fragments — a `styp` with brand `cmfl` says so (only before chunks that are not a fragment's first). `btrt` (buffer size, maximum, average) states TARGET bitrates — an encoder's configured values; omitted when unknown, as GPAC does.
- `avc1` or `avc3`: DASH-IF prefers `avc3` (parameter sets in the stream may change), Apple's HLS rules prefer `avc1`. A camera whose SPS never changes satisfies both with `avc1`, so it stays the default; `avc3` keeps the encoder's own SPS and PPS in front of keyframes (the track's if they came without).
- The epoch timeline: media time 0 = 1970, the segment grid starts at 0, segment K covers K × SegmentDuration — any two encoders name the same moment the same (898337874, ...). A live MPD then says `availabilityStartTime` 1970 and, with one nominal duration, `startNumber` 0; a static MPD still starts at the first segment, not 56 years of nothing. The segmenter learned a grid origin; numbers stay consecutive and a skipped slot is still reported.
- The DASH-IF Conformance Tool (Laravel, Docker via Colima) found one real thing: CMAF 3rd edition §9.2.1 wants video with `trun` version 1 (or version 0 plus an edit list). Without B-frames both mean the same; ours is version 1 now. Every CMAF and global check passes on avc1, avc3, epoch and the live 1970-anchored MPD; its other failures are profiles we do not claim (DVB, HbbTV, Low-Latency, CTA-WAVE). Getting it to look at segments at all took three fixes on its side: a synchronous queue (its CLI otherwise never downloads one), a fresh container per run (stale markers), and a one-line patch to its Low-Latency module (it crashed on every SegmentTimeline). No tool checks `prft`, `btrt`, `lmsg` or `cmfl`: GPAC (`MP4Box -diso`) shows them, livesim2 (C1.15d) is the first to act on `lmsg`.
- ffmpeg (HLS) and GPAC (DASH) decode all 250 frames of avc1, avc3 and epoch output, pixel-identical. Filler on input loss (`slat`, a SHALL when it happens) needs H.264 skip frames written bit by bit — its own step, C1.15c2.
- 10 tests, 111 for the recorder on the Mac (`-Werror`, ASan + UBSan); 451 on the P4.

#### C1.15c2 — filler when the camera goes quiet: P_Skip, a grey IDR, `slat`
- DASH-IF: on input loss the source SHALL keep the track going with valid CMAF segments of filler, marked `slat` so a receiver may replace them later. Valid means real H.264 — written here without an encoder, bit by bit from the stream's own SPS and PPS, with Track A's `BitWriter` and escaping.
- Repeat = a P slice whose every macroblock is P_Skip ("copy the reference, motion 0, no residual"): the slice data is ONE number, `mb_skip_run` = the macroblock count; about 7 bytes at 720p, and the decoded picture is byte-identical to the last one. Grey = an IDR of I_16x16 macroblocks with DC prediction and no coefficients: DC with no neighbours predicts 128, so the picture is Y=U=V=128 — `00100 1 1 1`, exactly one byte per macroblock (3600 bytes at 720p). Black would need a real coefficient in every macroblock.
- Why both: a segment must start with a keyframe, so a segment of filler only starts with the grey IDR; the interrupted segment ends with the frozen last picture (partly real: no `slat`).
- Filler continues the real stream's numbering, read from each frame's slice header (only its first 64 bytes are unescaped): `frame_num` + 1 — but not after a non-reference picture (§7.4.3) — and `pic_order_cnt_lsb` + 2 for POC type 0 (the P4 uses type 2: nothing to write). Two IDRs in a row need different `idr_pic_id`s. The syntax depends on the parameter sets: a non-reference slice has no marking bit, a PPS with deblocking control needs `disable_deblocking_filter_idc` — the tests read every picture back with Track A's parser to catch exactly this.
- Frames that come back after filler refer to pictures the decoder no longer holds: they are dropped (filler takes their place, the frame rate stays) until a keyframe, which starts a segment of its own (`Segmenter::cut()`). Found by the tests: the segmenter accepts keyframes up to 5 % early, which put the grey IDR one frame before the grid point — filler makes its own keyframes, so they go on the first frame at or after it.
- CAVLC only: skipping in CABAC needs an arithmetic coder. The P4 is Constrained Baseline (CAVLC); the x264 High clip is refused with that message.
- A 3.5–6.2 s gap in a Baseline clip: ffmpeg (HLS) and GPAC (DASH) decode 250 frames, identical in both — real 0–3.52 s, frozen to 4 s, grey 4–7 s (the silence and the dropped frames until the camera's keyframe), real from 7 s; `slat` on exactly the two filler-only segments. The Conformance Tool's CMAF checks pass; it adds that DVB, HbbTV and CTA-WAVE do not accept Baseline at all.
- 7 tests, 118 for the recorder on the Mac (`-Werror`, ASan + UBSan); 458 on the P4.

#### C1.15d — standard receivers: livesim2 and nagare-media
- Read the receivers before using them. livesim2's `cmaf-ingest-receiver` (DASH-IF's own) takes Interface-1 as `channel/track/<segment>.cmfv` — our default names, with the channel in the publishing point; it stores segments under its own names and writes its own MPDs. nagare-media ingest takes Interface-2 (`/<app>/<name>.str/...`, extension and MIME type must match Table 6) and stores each upload as is; its Interface-1 handler only knows the deprecated `Switching(...)/Streams(...)` long POST — still useful, because its chunk parser checks every chunk's box order and each `moof` against CMAF.
- Both receivers listen on every interface, so they run in Docker on a private network, as Linux binaries built from source with Go; `apps/ingest_push.sh` replays `uploads.txt` from a container (curl, in order, stop at the first non-2xx). Plain HTTP: mutual TLS belongs to our own receiver (C1.18).
- livesim2: every upload accepted; the stored tracks decode to the same 250 frames as ours — plain, with a gap (frozen + grey), chunked; our init segment stored byte for byte; its MPD's bandwidth is our `btrt` average; "Received lsmg indicating last segment" once per run. nagare: the Interface-2 trees are byte-identical to ours (`diff -r`); its chunk parser accepts our `styp cmfl` / `prft` / `moof` / `mdat` chunks and its fragments decode to the same frames.
- Found: no receiver acts on `slat` (livesim2 reads it and stops there; nagare has a TODO). livesim2 counts `mfhd` from 0 by default — ours starts at 1, so it renumbered mid-stream and overwrote a stored segment; its channel setting `startNr: 1` (as for AWS MediaLive) fixes it.
- The `mfhd` question: with chunks, our `mfhd` rises by 1 per `moof` (1, 5, 9 at the segments' starts). livesim2 expects +1 per SEGMENT — its own generator gives every chunk of a segment the segment's number — so for chunked input it never sees two consecutive numbers and writes no MPD. nagare expects +1 per chunk, and ISO 14496-12 defines the number per fragment ("in increasing order"). Two reference receivers disagree; we keep ISO's and note livesim2's limitation.
- Mistakes of mine the checks caught: zsh does not split a variable into words (a loop over "dir options" pairs ran with defaults); `sort -t- -k2` on a path that contains `build-cmaf` sorted the wrong field and lost a second of frames — nagare had them all. A live playlist without `ENDLIST` makes ffmpeg wait forever: decode the stored files instead.
- Apple's `mediastreamvalidator` waits for the Apple tools (C1.15d2).

#### C1.15e — Matter's Push AV on top of the library: settings, and sessions
- Matter's CMAF ingestion is DASH-IF Live Media Ingest v1.2 with its own names (`session_N/<track>/segment_1001.m4s`, `<track>/<track>.init`, `index.m3u8`, `<track>/index.m3u8`, `index.mpd`), Interface-1 without a manifest, DASH and HLS manifests only at the start and the end (HLS: `EVENT` without segments first; every `#EXTINF` with `ENDLIST` as the last line at the end), and `X-EXTINF-duration` on every HLS segment. Every one of these is a SETTING of `src/ingest` — templates, `first_segment = 1001`, `start_and_end`, the `on_segment` hook — collected in `matter_push_av::ingest_config()`. Nothing Matter went into the library; it gained one generic call, `segment_due()`.
- The one concept Matter adds is the SESSION: after five minutes (continuous trigger) or on every trigger a new one begins, whole on its own — manifests, init segment, segments from 1001 again — while SessionNumber goes on (persisted by the Node). `Transport` runs one `IngestSession` per session and switches only at a keyframe that starts a segment anyway, so a session is always whole segments.
- The spec's example lists became the tests, matched exactly: single track and three sessions in all three interfaces, the multi-stream lists without their audio line. What cannot be done yet — audio, DASH with several tracks — is refused with a message. Matter's limits are checked: track names 1–16 characters and unique, segment numbers ≤ 9999, SessionNumber from 1.
- A 10 s clip in three 4 s sessions decodes to the source's 250 frames in all three interfaces. ffmpeg's HLS reader blocks the `.init` extension "for security reasons" — Matter's own reference server passes `-allowed_extensions` to its ffprobe for the same reason.
- Matter says a chunk costs 144 bytes; ours is 104 (`moof` + `mdat`), 156 with DASH-IF's `prft` and `styp cmfl`.
- `apps/ingest_tool.h` (file reading, folder sink) is now shared by `cmaf_ingest` and `matter_push_av`; `cmaf_ingest`'s output was compared before and after: byte-identical.
- Left: filler does not start new sessions yet (a camera silent for over five minutes), with the camera wiring.
- 8 tests, 126 for the recorder on the Mac (`-Werror`, ASan + UBSan); 466 on the P4.

#### C1.15f — Matter's reference server: what passes, a confirmed bug, and a stale rule
- `push_av_server` (connectedhomeip `src/tools/push_av_server`) runs unchanged from the checkout: a Python 3.12 venv in `build-cmaf/receivers/` with its Hypercorn patch (without it the server cannot see client certificates), strict mode, `localhost` only (mDNS stays off without `--dns`), certificates that live one hour. `apps/ingest_push.sh` now passes curl options: `--http2` and the client certificate, as Matter requires.
- Interface-1 (plain, chunked) and DASH, three sessions each: no errors. HLS following the spec is refused at its first media playlist: the server wants no playlist type at first and `VOD` at the end; the spec says `EVENT`. History: the server's HLS checks implemented the spec text of February 2026, and the spec switched to `EVENT` eight days later; the server was never updated.
- And every HLS segment is refused — a confirmed bug: HTTP/2 sends header names in lowercase (RFC 9113), the server puts them into a plain dict (`api.py:143`) and looks up `X-EXTINF-duration` with capitals (`validation.py:371`). Its tests hand the validator a dict with capitals, which no real request has. Proven step by step: the verdict, `curl -v` showing the header leave in lowercase, the code lines, and a scratch copy with only that line fixed, under which HLS with one and two tracks over three sessions passes.
- The spec stays the default; the server's older rule is an option of the Matter example (`reference_server_playlists`, `--reference-server`), off by default.
- Re-checked on connectedhomeip `master` (2026-12-08): both issues unchanged, nobody has reported the header bug; `master` added stricter Interface-1 checks (sessions from 1 in order, init first, no manifests) — ours pass. Why CI never sees HLS: the Linux camera-app supports Interface-1 and DASH only, the `TC_PAVST_*` tests never pick HLS, and Interface-2 (DASH, HLS) is still provisional ("P, M") in the spec. Certification today means Interface-1.
- Both issues written up for upstream (`build-cmaf/receivers/push_av_server_issues.md`); filing is the user's decision — and the spec repository is member-only, so a public issue quotes the spec text, not its commits.
- 1 test (the option), 127 for the recorder on the Mac (`-Werror`, ASan + UBSan); the P4 build compiles.

#### C1.15g — the server checks, repeatable: expectations, not just "pass"
- Two scripts replace the session's one-off commands, one command each. `apps/pavs_check.py` runs Matter's reference server UNCHANGED — from the checkout, or `--master` from a shallow clone in `build-cmaf/` — with its venv (one per set of requirements; the checkout and master differ by a line) and Hypercorn's patch made once, pushes the Matter example's uploads over HTTP/2 with a client certificate, and compares the server's own verdict with written expectations. `apps/receivers_check.py` runs livesim2 and nagare-media in Docker on a private network (building them from source if missing) and repeats C1.15d's checks.
- Expectations, not "pass": Interface-1 and DASH must pass; HLS must be refused at the known upload for the known reason. A known failure is a correct result — and the day upstream fixes something, the run says "not as expected": an alarm for change, not just a light.
- No copy and no patch of the server: certification uses the real one. Matter HLS is proven instead with a standard receiver: nagare stores it byte-identical, and every session decodes to the source's 250 frames. Matter's own HLS rules stay with the unit tests (C1.15e).
- Found on the way: with two video streams ffmpeg prints NAL-size messages while it PROBES the multivariant playlist — each variant alone is clean, GPAC decodes the multivariant playlist cleanly, the frames are identical. The check now decodes each variant with ffmpeg and the multivariant playlist with GPAC, as a player plays one variant.
- Both scripts: everything as expected, on the checkout and on master (d1c0f42).

#### C1.15h — patching the reference server, for testing: documented, never in its tree
- Decided: the server may be patched to test our HLS end to end — but only as small patch files in our repo (`apps/pavs_patches/`), applied by `pavs_check.py --patched` (or `--patch 0001`) to a THROWAWAY copy in `build-cmaf/`. The checkout and this repo never hold a modified server, and the unchanged server stays the run that predicts certification.
- One patch per issue: 0001 looks `X-EXTINF-duration` up case-insensitively; 0002 is the current spec's HLS rule as server code (`EVENT` in the first playlist, `ENDLIST` as the last line of the final one, no `VOD`). One patch each makes the effect of each fix visible: with 0001 alone our HLS still stops at the playlist rule, with 0002 alone it gets further and stops at the header — the two issues hide each other.
- The expected outcome comes from rules (`expected()`: which patches, which playlist style), not a hand-made list: 4 modes × 6 cases from about ten lines, each saying why. With both patches our spec-conformant HLS passes completely — one and two streams, three sessions — on the checkout and on master; the `--reference-server` output then fails, correctly, since that option exists only for the old rule.
- A patch that stops applying stops the run: upstream changed that code — perhaps fixed it. Then the patch goes, and with both fixed, the folder and `--reference-server` too.
- `apps/pavs_patches/README.md` holds the rules, every combination's expected outcome, and the full write-up for upstream (moved into git from `build-cmaf/`), each fix exactly as tested.

#### C1.16 — HTTP/2 framing: nine bytes, a preface, and strict rules
- HTTP/2 carries HTTP's meaning in binary FRAMES, each with the same 9-byte header: 24-bit length, type, flags, 31-bit stream id (0 = the connection). `00 00 06 | 04 | 00 | 00 00 00 00 | 00 03 00 00 00 64` is SETTINGS, MAX_CONCURRENT_STREAMS = 100. TCP has no boundaries, so the reader is incremental — the tests feed it one byte at a time.
- A client opens with the 24-byte preface `PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n` — an HTTP/1.1 server fails on it at once instead of misreading frames as text; ours checks it byte by byte and refuses `GET / HTTP/1.1` with PROTOCOL_ERROR. Then both sides send SETTINGS first and ACK the other's; defaults hold until stated (64 KB window, 16 KB frames, push on — so a client says ENABLE_PUSH 0). PING comes back with the same 8 bytes.
- Every broken rule is a connection error: a GOAWAY with its code (SETTINGS on a stream, a frame over MAX_FRAME_SIZE, an even stream id from a client, an interrupted header block, an invalid setting) — each one tested. Unknown frame types and settings are IGNORED (§5.5): that is how HTTP/2 grows; `nghttpd` sent setting 9 (RFC 9218) and we carried on, as we must.
- The connection is SANS-I/O: bytes in, bytes out, callbacks. Two connections talk in memory in a test; the same code sits behind TCP in `h2_server` / `h2_client`, runs on the P4, and will sit behind TLS in C1.19.
- Answering before understanding: without HPACK the server cannot read a request's header block, but `:status 200` is entry 8 of HPACK's static table, so the whole response header block is the byte `88` — curl and nghttp2 both read it as `:status: 200`.
- Real peers as teachers: curl raises its windows to 10 MB (and the connection's by ~1 GB) at once, and Huffman-codes `:authority` (`41 8b ...`); `nghttpd` answers with an 83-byte compressed block — exactly why C1.17 is HPACK. A 100 000-byte PUT, more than the default 64 KB window, arrives because received bytes go straight back as WINDOW_UPDATE (respecting the PEER's windows when sending is C1.18).
- A tool's log came out empty: stdout was buffered (not a terminal) and the process was stopped before flushing — line buffering fixed it.
- 6 tests, 133 for the recorder on the Mac (`-Werror`, ASan + UBSan); 473 on the P4.

#### C1.17 — HPACK: a static table, a shared dynamic table, a Huffman code
- Three ways smaller: the STATIC table (61 headers; `:method GET` is entry 2, the byte `82`), the DYNAMIC table (what either side sent, newest first from 62; afterwards one byte), and a fixed HUFFMAN code (`www.example.com` in 12 bytes, not 15). The first bits of a byte say what follows: `1` indexed, `01` literal added to the table, `0000` literal not added, `0001` never added (secrets — no proxy may index it either), `001` table size update (only at a block's start).
- Numbers are prefix integers: the low bits of the first byte, then 7 bits per byte — 1337 with a 5-bit prefix is `1f 9a 0a`.
- The dynamic table is state SHARED across the connection: entries cost name + value + 32, the oldest drop out, and both sides must agree exactly — blocks are decoded in order, and any HPACK error ends the connection. Seen live: nghttp's first request 52 bytes, the next two 14 bytes, four headers as references to entries 62-65.
- Decoder and encoder need not be equal: the decoder reads everything a peer may send; ours encodes simply — static entries as one byte, the rest as literals WITHOUT indexing, Huffman when shorter, names lowercased — no state to keep in step, deterministic output. A Matter segment upload's request headers: 97 bytes (127 raw).
- Huffman decoding with ~1 KB: the code is canonical (same-length codes are consecutive numbers), so after each bit one comparison against the first code of that length.
- Every malformed input has its refusal (index 0 or past the tables, overflowing integers, strings past the block, padding > 7 bits or not all ones, EOS in a string, a size above ours, a size update after a field).
- Generated, not typed: the static table, the 257 codes and all 16 Appendix C examples come from the RFC text (`apps/gen_hpack_tables.py`, which checks its own parse) — and all 16 passed on the first run. Three failures were my expectations (`PUT` gains nothing from Huffman; a mislabelled case; `3fe11f` is exactly the 4096 limit). The P4 build caught a `printf("%u")` with a `uint32_t` that is a `long` there.
- 5 tests, 138 for the recorder on the Mac (`-Werror`, ASan + UBSan); 478 on the P4.

#### C1.18a — streams and flow control: h2spec 146 of 146
- A stream has a life: idle -> open -> half-closed (local or remote) -> closed. "Half-closed (remote)" means the peer has finished sending and we may still answer. A frame that does not fit the state is an error — and C1.16's "everything is fatal" splits in two: a STREAM error (RST_STREAM; only that request fails) or a CONNECTION error (GOAWAY), as each rule of §5.1 and §6 says.
- How a stream closed decides what its late frames mean: after OUR reset they are ignored (they were in flight); after the PEER's reset they get STREAM_CLOSED; after a normal close (both END_STREAMs) they are a connection error. So the connection remembers the newest closed streams and how each closed.
- A refused stream (over our concurrent limit, or depending on itself) still hands over its header block: HPACK's dynamic table must see every block, used or not — a decoder that skips one is out of step for good.
- Flow control when sending: DATA needs room in BOTH the connection window and the stream window (65535 at first); what does not fit waits per stream and goes out as WINDOW_UPDATEs come — in turns, frame by frame, so one big upload cannot starve the others (tested: `1:16384 3:16384 1:16384 3:16383`). A new SETTINGS_INITIAL_WINDOW_SIZE shifts every stream window by the difference — even below zero, and then nothing moves until updates lift it. Only DATA counts; HEADERS are never held back.
- HTTP's own rules sit apart (`message`): lowercase names, pseudo-headers first and once, no connection-specific fields (HTTP/2 does that itself), te only "trailers", a non-empty :path, content-length equal to the body — a malformed request is a stream error.
- h2spec, the conformance suite: 109 of 146 before, 146 of 146 after — also against the ASan + UBSan build, its hostile input leaving no report. My first fairness test checked too little (one stream had finished before the other had data); the real one starts both with a closed window and checks the exact frame order. The P4 build caught a missing `<algorithm>`.
- 6 tests, 144 for the recorder on the Mac (`-Werror`, ASan + UBSan); 484 on the P4.

#### C1.18b — the upload client, and segments that stream out
- Decided for memory, latency and spec: segments are SENT WHILE BEING MADE wherever nothing needs the whole segment first. A whole-segment upload holds the segment (1-2 MB at 4 Mbit/s; the earlier ESP port reserved 2 MB) and starts a segment late; streaming holds one chunk and a bounded queue — live, each 500 ms chunk left 1-7 ms after its last frame was captured. Streamed segments are byte-identical to whole ones but for where `lmsg` sits.
- A protocol rule can forbid it: Matter's HLS header `X-EXTINF-duration` needs the duration, known only at the end, while headers go first — those segments go whole, automatically.
- One box moved: the segmenter writes a segment's `styp` with its first `moof` (nothing left earlier anyway). So `slat` (known from the first frame) still fits, and `lmsg` goes in-band — the last chunk's `styp`, or the segment's own for a one-chunk last segment.
- Flow control becomes backpressure: past a high-water mark a stream is not `writable()`, below half of it `on_writable` fires once — a producer that waits holds about the high-water mark per stream (tested: released exactly below 16 KB).
- Failures differ in whether a retry is safe: REFUSED_STREAM or a stream above GOAWAY's last were never processed (retry elsewhere); a reset after processing began, or a malformed answer, may have had an effect.
- Multiplexing does not respect upload order: answers come back in any order (21, 33, 31 in a parallel replay), but a manifest must not finish before the segment it names — `h2_upload replay` is serial by default; the live session issues requests in order. Cancel is one RST_STREAM CANCEL: the server saw the chunk, the reset, our GOAWAY.
- The earlier ESP port (esp-matter `camera_classic/main/pushav`) was reference only: the upstream shape worth keeping, what not to inherit (HTTP/1.1, whole buffers), and P4 lessons for C1.24 (4 KB writes; small TLS buffers for the AES DMA pool). Where our code will live is decided in C1.25's row.
- My bug: `replay` hung — a timer held a reference to a callback that had been destroyed; in event-driven code, what a timer can reach must outlive the loop.
- 7 tests, 151 for the recorder on the Mac (`-Werror`, ASan + UBSan); 491 on the P4; h2spec still 146/146.

#### C1.18c — our own receiving entity, and what the reference receivers do not check
- The receiver's side of DASH-IF §5.3: 404 not our publishing point, 403 a path we never take (`..`), 415 the content type is not Table 6's for the extension, 412 a segment before its track's CMAF header, 400 broken bytes; 201 new, 200 replaced. 412 is why the upload order is a rule: a segment means nothing without its header.
- A segment is checked as part of its track: its `moof` refers to the header's `moov`, so header + segment go through `check_cmaf` (C1.5). The track is the folder — DASH-IF's names and Matter's `session_N/` both work without knowing either.
- Files are judged by content (`ftyp`+`moov` a header, `styp`/`moof`/`prft` a segment); the name only decides the content type.
- Refuse what is broken; report what is only odd: a decode-time gap is accepted and reported (a camera may come back after an outage). My first version called a resend of the last segment an overlap — but §5.3 tells clients to retry, so a retry is not a problem.
- The reference receivers are not validators: nagare stored an MPD that was not XML, a truncated segment, a segment with no header; livesim2 answered 500 where §5.3 says 412; neither refuses `..` (both resolve it inside their storage). The plan said "refuse as they do" — the evidence changed the plan's test, not the other way round. Accepted by the reference is not correct; our own checks stay.
- Sans I/O again: one `Receiver` runs in unit tests (Mac, P4) and behind real HTTP/2 in `h2_receiver`, about 200 lines because the connection core did the hard part. Our whole stack end to end — `h2_upload` → HPACK → framing and flow control → our receiver — stores trees byte-identical to what was sent, and to nagare's.
- 3 tests, 154 for the recorder on the Mac (`-Werror`, ASan + UBSan, the receiver live too); 494 on the P4.

#### C1.19a — TLS 1.3 sessions: who is who, and how implementations say no
- TLS 1.3 in one round trip: key shares in the hellos, everything after ServerHello encrypted (the certificate too), each side proving itself by its chain plus a signature over the conversation (CertificateVerify). A fresh P-256 key pair per connection is forward secrecy — why Matter forbids PSK-only resumption.
- A certificate is checked three ways, each failure named: the chain to a trusted root, the name (DNS or IP entry), the dates. A clock still at 1970 makes every certificate "not valid yet" — Matter refuses to start a transport before the time is known (InvalidTime). Intermediates must be sent: even `openssl s_client -cert` sends only the first certificate (`-cert_chain` adds the rest), and without it our receiver correctly refused.
- Mechanism vs policy, for every user: the server is always checked, with no switch; the client certificate is optional in the library (DASH-IF allows Basic/Digest too) and mandatory in Matter's adapter (CCDID null → InvalidTLSEndpoint); no "dev mode" in product code — development is made easy by tooling instead.
- TLS 1.3's surprise: the client finishes first. A server refusing its certificate is heard only afterwards — `on_connected`, then `on_failed` — so an uploader's first request may fail right after a handshake that looked fine.
- Implementations say no differently: an mbedTLS server encrypts its mid-handshake refusal with keys the client already dropped, and cannot read a client's mid-handshake alert — both arrive as a bad record MAC (an OpenSSL server's `certificate_required` reads fine); a TLS 1.2-only server answers a 1.3-only client with `handshake_failure` (mbedTLS) or `protocol_version` (OpenSSL). Our messages name the likely cause, and our receiver answers HTTP 403 instead — a layer that can carry a reason.
- Sans I/O a third time: records in → plaintext out; TLS and HTTP/2 do not know each other. Every input is plain data (DER, hostname, key reference), so in the split it crosses the link while the key stays where the upload happens.
- On the P4: the camera's handshake costs 65-91 ms (an RSA server is CHEAPER to verify; signing is the expensive side, 427 ms on our RSA server); memory is the real cost — about 28 KB of internal RAM per connection (16 KB receive buffer), and Matter wants two per fabric (C1.24). A switched-off option is silent: the P4 never checked certificate dates until HAVE_TIME_DATE.
- The proof: push_av_server unchanged, with OUR client (TLS 1.3 + HTTP/2 + HPACK, its RSA keys), gives every result curl gives, and stores our client certificate with each upload.
- 8 tests, 162 for the recorder on the Mac (`-Werror`, ASan + UBSan, the tools live too); 502 on the P4.

#### C1.19b — the device's own key: a request is a proof of holding it
- Three parties, three checks: the device makes a key and a CSR (its public key, signed by its private key) and signs the controller's fresh 32-byte nonce; the controller checks the CSR's signature, the nonce signature, and that both are the SAME key (the nonce makes it fresh, not a replayed CSR); the CA signs a certificate for that key and picks the name — push_av_server ignored our subject, as the spec warns.
- The private key never exists as bytes: made inside PSA, only a key id comes back, export is NOT_PERMITTED; CSR, nonce and TLS's CertificateVerify all ask PSA to sign. connectedhomeip's example stores key bytes; an id lets hardware take PSA's place later. Persistent = PSA keeps it under its id (files on the desktop, NVS on the ESP32).
- One signature, two encodings: raw r ‖ s, 64 bytes (PSA, Matter's ec-signature) and DER SEQUENCE { INTEGER r, INTEGER s }, 70-72 bytes (CSRs, certificates, TLS).
- Deterministic ECDSA (RFC 6979): the same nonce signed twice gave the same bytes — k comes from the key and the message, not a random generator; a repeated or guessable k gives the private key away (the PlayStation 3). A failing test that was a lesson, not a bug.
- "The certificate is for this key" needs only public data: compare with the key the CSR carried. Matter's whole table can sit on the control side of the split with public data; the key stays on the streamer.
- Knowing the wire format beats the API: mbedTLS 4 hides a parsed CSR's signature, so it is read from the bytes after the CertificationRequestInfo.
- A bug the tests could not see: `destroy_key` never started PSA — fine inside the test program (already started), silently nothing in `tls_device`. Every entry point sets up what it needs, and failures are reported.
- End to end against push_av_server unchanged: our PSA key's CSR signed by the server, every case uploaded with that certificate and the key inside PSA. P4: key 0.7 ms, CSR 30 ms, nonce signature 14 ms (signing in software, verifying in hardware).
- 7 tests, 169 for the recorder on the Mac (`-Werror`, ASan + UBSan); 509 on the P4.

#### C1.20a — the uploader: recovering is the design
- An uploader is a policy, not a pipe: DASH-IF §5.3/§6.2 as rules — connect within about a segment, a new connection to the same URL after a network error, resend what was cut short if the outage was short, otherwise the live edge; the CMAF header again after any error answer.
- Order belongs to the content, not to HTTP/2: segments overlap; a manifest or header waits until everything before it is answered (a manifest must not name a segment the receiver lacks; a segment needs its header — 412).
- Latency and resendability both: segments stream chunk by chunk AND a copy stays until answered, within a byte budget (3 MB ≈ 3 segments) — "a short outage" becomes a memory size; past it the oldest go, reported lost, and the recording continues at the live edge.
- Outages vs settings: 5xx, a dropped connection, REFUSED_STREAM, GOAWAY are retried with backoff; 404, 415, an untrusted certificate, no common TLS version fail at once with the server's reason; 400/403 once more, then failure.
- Sans I/O with time as an input: the driver gives the time and moves bytes; a fake clock replays a 7-second outage in microseconds, the same code runs on the P4 — and the driver must give the time first (bug: a deadline already past).
- A loss is noticed inside a TLS or HTTP/2 callback: those objects are parked and destroyed at the next call from outside, never under their own feet (the real outage under ASan: clean).
- Each test layer caught its own bug: the exact answer order (the header queued behind its segment), the live run (the clock at 0), a mistake in my own script (a refused connect took 4 s — it arrives as POLLHUP, which the loop gives only to readable watchers).
- Live: the receiver stopped for 3-7 s mid-recording → backoff, reconnect, header, the cut-short segment again, every segment stored, 0 lost.
- 7 tests, 176 for the recorder on the Mac (`-Werror`, ASan + UBSan, the tools live too); 516 on the P4.

#### C1.20b — the recorder's interface: promises, profiles, and where rules come from
- An interface is a set of promises: push_frame never blocks the camera (copy, queue, post); everything else runs on ONE thread, so the core needs no locks; events come from that thread; frames as encoders make them (Annex B, a monotonic capture time).
- Two clocks, one timeline: decode time from the capture clock; UTC read once at the first keyframe, every frame UTC₀ + the same offset — a wall-clock jump cannot bend the media.
- Dropping has rules: a full queue drops until the next keyframe (a P-frame without its predecessors is useless). A gap the filler cannot fill (unreadable slices) first ended the whole recording — now it is left and reported: a defect in the media must never be fatal.
- Profiles instead of conditions: the library drives a Producer from a factory; Matter's adapter brings sessions, names and its resend rules — no `if (matter)` in the library.
- Know where a rule comes from: DASH-IF says resend the header after errors and what got 400/403; push_av_server refuses both. Baking that into Matter's defaults was wrong (corrected with the user): the Matter spec says nothing about retries, the certification tool does. Defaults follow spec and DASH-IF; every push_av_server adaptation sits behind ONE `reference_server` switch; production servers (SmartThings) keep the recovery.
- Proving absence: link_check.sh lists pushav's symbols — none of Track A's libraries or chip::, and the recorder's must be there.
- A plain C program (pushav.c, its own Annex B splitter) keeps the header honest: opaque handles, PEM strings, callbacks with a context, profiles as opaque pointers.
- Each place its trap: a self-referencing timer (a leak, by reading), a missing bitrate found only at the first keyframe (now refused at add_video_track), and on the P4 a plain std::thread gets 3 KB of stack — explicit stacks everywhere.
- A limit found: DASH-IF names HTTP/1.1; the recorder speaks HTTP/2 (Matter's requirement) — C1.20c, optional.
- Every frame arrives: 250 of 250 decode identically from every interface; push_av_server through the recorder as expected, also with the device's PSA key.
- 8 tests (7 recorder, 1 uploader), 184 for the recorder on the Mac (`-Werror`, ASan + UBSan, pushav live too); 524 on the P4.

#### C1.22 — clips: keyframe on trigger, and who owns what
- "Must" vs "may": MaxPreRollLen is a maximum ("can be included"); the one obligation is that the segment holding the trigger is sent whole. The pre-roll ring moved down (after C1.28, before motion zones).
- Remove the problem instead of solving it: ask the encoder for a keyframe at the trigger and start a fresh segment there — no trigger lands mid-segment, nothing from the past is needed; the cost is one extra IDR.
- Don't rebuild what certification checks elsewhere: upstream's PushAVTransport (what TC_PAVST_* tests) decides WHEN; the recorder knows HOW (begin at a keyframe, hold a length, extend, end cleanly). Reading the code to integrate with showed the interface to build.
- Idle costs nothing: between clips push_frame returns at once (one atomic flag, set synchronously in begin_clip so the keyframe asked for is never refused).
- Two clocks, two jobs: a clip's length in capture time from its first keyframe (exact: 1 s = 30 frames in the tests); wall time only as a backstop when frames stop.
- Sessions belong to the protocol: the recorder counts clips; Matter's profile continues session numbers across clips (a long clip splits) and tells the app the next number to persist; the generic profile can use clip_N/ folders.
- Order is a contract: on the app's loop stop() overtook a queued begin_clip — now queued too.
- From the user's reference branch (esp-matter v1.7te2_avanalysis_factory): a 0.3 s commissioning lag plus whole-second NotBefore checks breaks certification — the device clock runs 2 s ahead after SetUTCTime; the SDK's certificate table holds the TLS key (recorded for C1.25).
- Live: two triggered clips (50 and 63 frames) decoded; push_av_server: two clips → session_1, session_2.
- 5 tests, 189 for the recorder on the Mac (`-Werror`, ASan + UBSan); 529 on the P4.

#### C1.22b — a browser player on our recordings
- What a browser needs that our receiver does not give: plain HTTP/1.1 (no HTTP/2 without TLS in browsers), CORS, and the `Date` header exposed to scripts — the live MPD's UTCTiming makes the player read the server's clock from a HEAD; without the exposed header live timing breaks silently.
- Persistent connections matter: Python's simple server answers HTTP/1.0 and closes after every file; GPAC (and players generally) reuse connections and failed every segment.
- A second independent client before a human looks: GPAC played the finished recording, joined the live one mid-way at the live edge (segments 4 → 7 as they came, real time), and a finished clip.
- Shell detail: bash runs a trap only after a foreground command ends — wait in the background so Ctrl-C stops the demo at once.

#### C1.24a — the P4 camera, recorded: what only real hardware shows
- Unit tests prove the logic; a long run on the real path proves the system: all tests passed, yet the first run crashed after 50 s and the second lost a third of its segments — minutes and a 34 ms Wi-Fi link through another chip, which tests never had.
- "Not leaked" can still be "never given back": the HTTP/2 connection remembered 128 closed streams, each keeping a segment-sized buffer (erase() keeps capacity) — reachable, so no leak checker sees it; the TREND did (PSRAM falling at the video bitrate). Mac: 18 → 33 MB for 20 → 60 s, now flat 12.8 MB.
- Throughput = window ÷ round trip: lwIP's 5760-byte send buffer at 34 ms carries ~1.35 Mbit/s — below the camera; the uploader fell behind slowly and silently. The status line now shows the backlog, which grows long before anything is lost.
- Live streaming depends on the device clock: the fallback read local build time as UTC (5.5 h ahead) and the player waited for a stream "starting in hours" — the same lesson as the +2 s certificate fix.
- Late is not lost: the camera stamps at dequeue; one stamp >80 ms late was taken for a gap — filler and dropped frames, ~4 s frozen. The camera's frame counter tells the difference; my first fix (moving the frame back) pinned the timeline to the counter, the test showed it; the right one keeps real times and skips gap handling when nothing is missing.
- Measure before answering "will it fit": core 0 25-33 % while recording (the recorder thread 17-23 %), 3-4 % idle; core 1 4-11 %; memory flat — live view should fit. New question: ~20 % of a core for ~2 Mbit/s of TLS (GCM's authentication in software?) — C1.24b.
- The board is part of the system: the C5 has its own USB power (a power cycle means both cables); after a crash only a power cycle frees the camera's encoder; lwIP's defaults suit small transfers; std::thread gets 3 KB of stack.
- Debugging is narrowing with evidence: 0x107 (same config as a working app → the C5 → its second power source), the crash (the stack → the memory trend → 128 buffers), the gaps (losses → "let go before sent" → falling behind → window ÷ RTT). My own slips (a sort on a path with '-', a regex's \10) were caught by checking a number a second way.
- End to end on hardware: P4 camera → recorder → TLS 1.3 + HTTP/2 over Wi-Fi through the C5 → our receiver → dash.js, live and as triggered clips (each on a real IDR 76-79 ms after the request), 0 lost.
- 2 tests, 191 for the recorder on the Mac (`-Werror`, ASan + UBSan); 531 on the P4.

#### C1.23a — a slow uplink, bounded
- A slow uplink needs a policy, not just a queue: the uploader keeps at most the resend budget (3 MB) of copies and at most a high water (64 KB) per stream inside HTTP/2; the camera is never slowed. Measured with a throttle (`set_upload_rate`, a token bucket in the socket driver) — the only way to see this on a fast LAN.
- WHICH segment goes decides whether anything arrives: the bandwidth a half-sent segment used is thrown away when it is cut. Order: a segment not sent at all; a copy already all in HTTP/2 (it still arrives); the newcomer itself; only last the one being sent (the fewest bytes out).
- The P4 found what the Mac clip missed: without chunks a segment arrives whole at its end (1.5 MB at once). Making room for it cut the segment 90% sent — and then let the newcomer go too: 66 of 67 lost. The trim now knows whose bytes are coming and stops once that one is gone. Reproduced on the Mac first (a 7 Mbit/s clip), then a test with a throttled link.
- A loss repaired keeps the contract: a substitute of the same number and span (grey picture, `slat`, `lmsg` if last), so every segment the manifests name exists and a player never meets a 404 — and in order: it takes the lost one's place in the queue (the receiver flagged gaps and overlaps when it came after the next segment).
- Cost in the wrong place: under the rate limit the uploader copied its whole held output (up to 64 KB) every 10 ms to send a few hundred bytes — the recorder thread at 50 % on the P4 for an eighth of the data. Found with a sampling profiler on the Mac; now a read position, and HTTP/2 is asked for more only when that runs short (Mac: 2.39 → 1.15 s CPU; P4: 50 → 22 %). Held output is also dropped when a connection breaks — it belonged to the old one.
- A test that fails is a question, not a verdict: the new test's first failure was its own frame (a length prefix for 400 bytes on a 1000-byte frame); the second was the test replacing losses later than the recorder does.
- What grey means: only a link slower than the camera for long (short dips fit the budget). The real answer is a lower encoder bitrate — moved to C1.24b; filler is the last resort.
- Results: P4 camera at 800 kbit/s — every 4th-5th segment whole, the rest substitutes, all in order, 0 receiver problems, memory flat at the budget, core 0 ~40 %. Mac, half rate: 13 of 20 whole, none cut, peak RSS 15.3 MB.
- 3 tests, 194 for the recorder on the Mac (`-Werror`, ASan + UBSan); the P4 unit tests (533) passed before the last fixes and were not rerun.

#### C1.23b — stop now, and notice a silent server
- Two ways to end: end_clip() finishes (the last segment, lmsg, everything uploaded); abort_clip() stops — Matter's Inactive reads like a procedure: drop the queue, cancel what is on the wire (RST_STREAM CANCEL), the container's closing uploads, PushTransportEnd. Generic in the library; Matter is the first user.
- Cancelled is not lost: nothing is replaced after a stop (Inactive allows only closing uploads) — a replacement asked for before the abort is not made after it.
- A manifest promises: the closing one names only segments KNOWN to have arrived — an unbroken run from the first. A segment can be stored while its answer is still on the way; it stays unnamed. My first test assumed otherwise; the race is real, the rule is right.
- Remember the exception, not the rule: the recorder keeps the few paths that did NOT arrive (losses, cancels) instead of every accepted one — memory stays flat in an hours-long recording.
- TCP does not say "dead" in useful time. An HTTP/2 PING does: any live peer answers it at once, however busy its application. Its clock starts when it LEAVES — behind a rate limit it may wait; counting from when it was made would call a slow link dead (a test proves it is not).
- Freezing a process (`kill -STOP`) is a better test of a silent server than killing it: the kernel still accepts TCP, nothing answers — what a hung server or a dropped Wi-Fi path looks like. Mac: detected ~9.5 s after the freeze; P4: ~10 s, a reconnect that timed out while frozen, recovered after the thaw, segments in order (the ones over the budget as filler).
- The certification server agrees: push_av_server took the closing MPD after our cancels and the next clip as session_2.
- The band matters: on 2.4 GHz the demo's frame loop (core 0, with the recorder and Wi-Fi) dropped frames; on 5 GHz none — noted for C1.24b.
- 4 tests, 198 for the recorder on the Mac (`-Werror`, ASan + UBSan); 538 on the P4.
---

## Concept coverage — every WebRTC concept, and where you build it

| Area | Concepts | Where |
|---|---|---|
| Transport | UDP, event loop, single-port demux | 1, 18 |
| NAT traversal | STUN, srflx, TURN (UDP), relay · TURN TCP/TLS, ICE-TCP | 2–7, 46–48 · B4 |
| ICE | gathering, priorities, checks, roles, nomination, trickle, consent, restart · mDNS | 15–17, 50 · B4 |
| Signaling | offer/answer (JSEP), SDP, BUNDLE, `a=rid`, generic signaling, Matter adapter · renegotiation | 10–14, 39 · B5 |
| Security | DTLS & roles, certificates, fingerprints, DTLS-SRTP, SRTP/SRTCP, replay · GCM | 19–22 · B5 |
| Media transport | RTP, RTCP (SR/RR/SDES/compound), SSRC, timestamps · header extensions | 30–32 · B1 |
| Reliability | NACK retransmit, PLI/FIR · RTX, FEC | 33–34 · B1 |
| Congestion control | pacing · TWCC, GCC, REMB, bitrate adaptation | 31 · B1, B6 |
| Codecs | H.264, Opus · VP8, G.711, HEVC | 27–30, 42 · B6, B7 |
| Video encoding | YUV, transform + quantisation, motion compensation, I/P/B, GOP, Exp-Golomb, NAL/SPS/PPS, rate control, own I_PCM encoder, P4 hardware encoder | 23–29, 35 |
| Receive pipeline | audio jitter buffer, A/V sync · video jitter buffer, frame assembly, DTX | 43–44 · B2, B5 |
| DataChannel | SCTP, TSN/SACK, partial reliability, DCEP, fragmentation, stream reset | B3 |
| Multi-stream / multi-party | multiple viewers, multi-stream, RFC 7728 pause/resume · SFU, simulcast, SVC | 38, 49 · B6 |
| Embedded + Matter | ESP-IDF port, HW encoder/crypto, Matter camera clusters, split mode | 8–9, 35–37, 39–41, 45, 51–52 · B7 |
| Recording / upload | frame bus, pre-roll, HTTP/2, TLS client certs, CMAF/fMP4, DASH-IF ingest | 30 · C1 |
| End-to-end encryption | SFrame | C2 |

## Milestones
- [x] Public IP from own STUN client (Step 3)
- [x] Chrome uses own STUN server (Step 5)
- [x] ESP32 prints its public IP (Step 9)
- [x] Two tabs call through your signaling server (Step 12)
- [x] ICE connected: your peer ↔ Chrome (Step 17)
- [x] ICE connected with signaling and streamer in two processes (Step 17b)
- [x] DTLS connected (Step 20)
- [x] `ffplay` plays a file from your own H.264 encoder (Step 28)
- [x] Chrome plays H.264 from your peer (Step 31)
- [x] Live camera from the ESP32-P4 in Chrome, 1080p25 (Step 37; 1080p30 is out of reach with the camera running)
- [x] **Your stack, a Matter camera, in the home (Step 40)**
- [ ] Two-way audio (Step 43)
- [ ] Connection through your TURN relay (Step 48)
- [ ] A Matter camera viewed from outside the home (Step 51)
- [ ] B1 Quality · [ ] B2 Video receive · [ ] B3 DataChannel · [ ] B4 Connectivity · [ ] B5 Session · [ ] B6 Multi-party · [ ] B7 Codecs + split mode — **all required**
- [ ] C1 Push AV: 1080p30 live + recording together · [ ] C2 SFrame — future

## Reading list
- **webrtcforthecurious.com** — the chapter matching each phase
- RFCs listed per step (only the cited sections)
- Matter spec (`~/chip/connectedhomeip-spec`): `webrtc.adoc` first, then Provider/Requestor, Camera AV Stream Management, Push AV Stream Transport
- RFC 8825 (WebRTC overview) — Matter requires all its IETF-required elements
- Wireshark filters: `stun`, `dtls`, `rtp`, `rtcp` (RTP: *Analyze → Enable heuristic → rtp_udp*)

---

## Log
*One entry per step, added with each commit.*


### Step 1 — UDP echo (`b127b10`)
- UDP is just datagrams: no handshake, no ACK, no "connection". Each `sendto` = one packet on the wire.
- Killing the server doesn't notify the client — UDP can't detect a dead peer. This is why ICE later sends periodic *consent* checks.
- One thread + `poll()` event loop handles sockets and timers together; no locks needed anywhere in the stack.
- Sockets are non-blocking: `poll()` says *when* data is ready, `recvfrom` never waits.
- RTT (round-trip time) is the key real-time metric — WebRTC measures it continuously.

### Step 2 — Raw STUN Binding Request (`c12e528`)
- A STUN message is a 20-byte header: type (2) | length (2) | magic cookie `0x2112A442` (4) | transaction ID (12).
- Binding Request = `0x0001`, Binding Success = `0x0101`. Request length is 0 (no attributes).
- Everything on the wire is big-endian; Mac/ESP32 are little-endian, so fields are shifted out byte by byte.
- The server echoes our transaction ID back — that's how replies are matched to requests over unreliable UDP.
- STUN retransmits on its own (500 ms, doubling) because UDP may drop packets.

### Step 3 — Parse reply → public IP
- After the header come attributes in TLV form: type (2) | length (2) | value, padded to a 4-byte boundary (length excludes padding).
- XOR-MAPPED-ADDRESS (`0x0020`): port XOR `0x2112`, IPv4 XOR `0x2112A442`, IPv6 XOR (cookie ‖ txid).
- XOR exists only to stop old NATs rewriting their own IP inside payloads — obfuscation, not security.
- The decoded address is my **srflx (server-reflexive) candidate**; tested against Google and Cloudflare STUN servers.
- My NAT preserved the local port (private 64014 → public 64014) — friendly NAT, P2P should work without TURN.
- First two bits `00` mark STUN, letting one UDP port carry STUN + DTLS + RTP (Phase 3).
- Network input is untrusted: every read is bounds-checked; bad length → reject, never read past the end.

### Step 4 — Own STUN server
- A STUN server does one thing: reply with the source IP:port that `recvfrom()` saw — the address *after* any NAT rewrote it.
- It's stateless (remembers nothing between packets) → cheap to run. TURN, by contrast, keeps per-client state and relays traffic.
- Response must echo the request's transaction ID; otherwise the client discards it.
- `serialize()` mirrors `parse()`: write length 0, write attributes, back-patch the real length.
- Padding seen on the wire: SOFTWARE "wr-stun step4" has length 13 but occupies 16 bytes (3 zero pad bytes).
- Message type = method + 2 class bits interleaved: Binding request `0x0001`, indication `0x0011`, success `0x0101`, error `0x0111`.
- SOFTWARE (`0x8022`) is optional and informational only. Attribute types `≥ 0x8000` are comprehension-optional (safe to ignore); `< 0x8000` are comprehension-required (unknown → reject with error 420).
- On localhost the "public" address is just 127.0.0.1 — there's no NAT in between.

### Step 5 — Chrome uses own STUN server
- Configured `iceServers: [{urls:'stun:192.168.0.137:3478'}]`; `createOffer` + `setLocalDescription` starts ICE **candidate gathering**. A data channel is enough to trigger it (no camera needed).
- Chrome sent a Binding Request to my server from the same socket it would use for media → host and srflx share the port (62458). The NAT mapping STUN discovers is the one media will use.
- **host** candidate is hidden as `<uuid>.local` (mDNS) so web pages can't learn the private IP. Priority `2113937151` → type preference 126.
- **srflx** candidate `192.168.0.137 62458 typ srflx raddr 0.0.0.0 rport 0`, `url: stun:192.168.0.137:3478` — from my server. Priority `1677729535` → type preference 100 (host is tried first). `raddr` blanked for privacy.
- On a LAN the srflx equals the LAN IP (no NAT); behind a real NAT it would be the public IP. Chrome simply trusts what the STUN server reports.
- chrome://webrtc-internals: must be open *before* the RTCPeerConnection is created; shows config, event log (`createOffer`, `setLocalDescription`, `onicecandidate`, `icegatheringstatechange`), signaling state `new → have-local-offer`. The empty `onicecandidate` = end of gathering. Candidate grid stays empty until there is a remote peer.
- `open -a "Google Chrome" "web/stun.html?..."` fails — `open` treats `?…` as part of the filename; use a full `file://` URL.

### Plan review — Matter camera spec (`~/chip/connectedhomeip-spec`)
- Matter requires **all IETF-required elements of RFC 8825** (WebRTC Non-Browser) → a Matter camera is a *full* WebRTC implementation (DataChannel, RTX, FEC, congestion control included).
- Camera = WebRTC Transport **Provider** (server) + **Requestor** (client). Three flows: controller offers (`ProvideOffer` → `Answer`), standby (`SolicitOffer` → camera `Offer`, up to 30 s), camera-initiated. Trickle ICE both ways; `EndSession`/`End` with EndReason.
- Each Matter stream = own `m=` line + SSRC; video lines carry RFC 8851 `a=rid` (max-width/height/fps/br); RFC 7728 PAUSE/RESUME controls streams without renegotiation.
- H.264 + Opus mandatory; HEVC/VVC/AV1/AAC-LC optional. ICE servers (incl. `turns:` with CAID root) come inside the command. In-home = host candidates only over CASE.
- Push AV Stream Transport = CMAF (fMP4) segments uploaded via DASH-IF ingest over HTTP/2 + TLS client certs — future Track C.

### Step 6 — FINGERPRINT (CRC32)
- FINGERPRINT (`0x8028`) = CRC32(message before it) XOR `0x5354554E` ("STUN"). It's error detection, not security — lets a receiver be sure a packet on the shared port is really STUN, not RTP/DTLS that looks like it.
- Two rules: it must be the **last** attribute, and the header length must **already include** its 8 bytes when the CRC is computed (patch length first, then CRC).
- Server drops requests with an invalid fingerprint silently and adds one to its reply when the request had one. A forged packet (`deadbeef`) was dropped.
- Google accepts fingerprinted requests but doesn't echo one — FINGERPRINT is optional in plain STUN; ICE makes it mandatory.
- CRC32 is table-driven (reflected poly `0xEDB88320`, init/final XOR `0xFFFFFFFF`); verified with check value `CBF43926` and the RFC 5769 sample response.
- On the new network Google reported a different public IP and a **remapped port** — this NAT doesn't preserve ports, so the camera must always ask STUN rather than guess.
- In a Chrome srflx candidate only the **IP and port** come from my server (XOR-MAPPED-ADDRESS); foundation, component, priority, type, raddr/rport, ufrag, generation, network-cost are all generated by Chrome.

### Step 7 — MESSAGE-INTEGRITY (SHA-1 + HMAC-SHA1)
- SHA-1 by hand: pad (`0x80`, zeros, 64-bit bit-length) to 64-byte blocks, 80 rounds of rotate/add/xor into five 32-bit words. HMAC = `SHA1(K⊕opad ‖ SHA1(K⊕ipad ‖ msg))` — the double hash defeats length-extension. Verified with RFC 3174/2202 vectors.
- MESSAGE-INTEGRITY (`0x0008`) = HMAC-SHA1 over everything before it; header length must count MI (24 bytes) but **not** a following FINGERPRINT. Order: `…attrs | MESSAGE-INTEGRITY | FINGERPRINT`. Compare in constant time.
- FINGERPRINT catches accidents (anyone can compute CRC); MESSAGE-INTEGRITY catches attackers (needs the key). Tampered message + recomputed fingerprint → integrity INVALID.
- STUN auth is optional: public STUN servers are open; **short-term** credentials (key = password) for ICE; **long-term** (key = MD5(user:realm:pass)) for TURN. Errors: 400 Bad Request (missing), 401 Unauthorized (bad HMAC); ERROR-CODE encodes class/number (401 → 4, 1). Error replies are unsigned.
- ICE credentials: each peer generates its own `a=ice-ufrag` / `a=ice-pwd` and sends them **in its SDP** over the secure signaling channel (Matter CASE). The password never appears on the media path — only as the HMAC key.
- ICE check = the same Binding Request, sent **peer to peer**, plus USERNAME `receiverUfrag:senderUfrag`, PRIORITY, ICE-CONTROLLING/CONTROLLED (tie-breaker), USE-CANDIDATE, mandatory MI + FINGERPRINT. The RFC 5769 sample request is exactly such a check.
- Flow per pair: request → success, triggered request back → success (pair valid both ways), controlling side nominates with USE-CANDIDATE → selected pair → DTLS → SRTP → consent checks.
- Key rule: each request/response exchange uses **one key — the password of whoever answers the request**. Requests carry USERNAME; responses don't (txid links them).
- STUN shows up three times: gathering (to a server), checks (peer↔peer), consent (peer↔peer).

### Step 8 — Portability pass (no exceptions, platform layer)
- ESP-IDF builds C++ with **exceptions and RTTI off** by default. The Mac build now uses `-fno-exceptions -fno-rtti` too, so anything that would break on the ESP32 breaks on the desktop first.
- `ByteReader` no longer throws: a **sticky error flag** — the first out-of-bounds read sets `ok() = false`, every later read returns 0/nullptr without touching memory. A parser does a run of reads and checks `ok()` once. Same protection against lying length fields.
- `src/platform/` is the **only** code that knows the OS (`#ifdef ESP_PLATFORM`): `fill_random()` (arc4random_buf / esp_fill_random hardware RNG) and `now_ms()` (steady_clock / esp_timer). Sockets, `poll()`, `fcntl` need no wrapper — lwIP provides the BSD API.
- STUN transaction IDs must be **unpredictable** (RFC 8489) — a guessable txid lets an off-path attacker inject a fake response — so they now come from the CSPRNG, not `std::random_device`.
- New tests feed malicious input: attribute claiming 500 bytes in an 8-byte body, 6-byte "header", sticky error flag. 21 tests pass.
- Limit of a desktop-only pass: it can't catch header differences between macOS and lwIP — that's what the real ESP32 build in Step 9 is for.

### Step 9 — 🎯 stun_probe on ESP32-P4 (Wi-Fi via C6, ESP-IDF 6.2)
- The **same** `src/` and `apps/stun_probe.cpp` run on macOS and on the ESP32-P4. Only `esp32/stun_probe/main/main.cpp` is ESP-specific: bring up Wi-Fi, then call `stun_probe_main()` — the same function the Mac's `main()` calls. The stack is an ESP-IDF component that compiles the desktop sources directly (`esp32/components/wr`).
- Result: `got IP 192.168.0.105` (host candidate) → STUN to Google → `182.74.241.53:64002` (srflx candidate), 20 ms RTT. Router preserved the port.
- The first real ESP-IDF build caught what the desktop couldn't: `<poll.h>` doesn't exist (use `<sys/poll.h>`), lwIP has no `gai_strerror`, and lwIP declares `AF_INET`/`inet_ntop` in `<sys/socket.h>`, not `<arpa/inet.h>`.
- ESP32-P4 has **no radio**. `esp_wifi_remote` keeps the normal `esp_wifi_*` API and forwards each call over **esp-hosted (SDIO)** to the ESP32-C6, which runs the real Wi-Fi. The C6 is flashed **once** with the esp-hosted slave (2.13.1); host and slave versions must match.
- Board is the **ESP32-P4 + C6 Core Board**, not the Function EV board: SDIO CMD=52, CLK=51, D0–D3=50/49/48/47, C6 reset GPIO54. With Function-EV pins the P4 got `sdmmc_init_ocr … 0x107` = nobody answering on the bus.
- Debugging lessons: read both chips' logs at the same time; a P4 crash loop keeps resetting the C6 (making it look dead); `0x49` ('I') during flashing means the target was running and logging instead of in download mode.
- ESP-IDF 6.2 lives in a separate git worktree (`~/esp/esp-idf-v6.2`) so v5.5.5 stays intact for esp-matter/KVS. Wi-Fi credentials stay in a git-ignored `sdkconfig.defaults.local`. Flash at 2000000 baud.

### Plan review — P4 camera pipeline, video encoding, stream + record
- P4 capture is `esp_video` (V4L2-style, `/dev/video0`); the ISP turns the sensor's RAW10 into YUV420; the `esp_h264` hardware encoder is Baseline, one 1080p30 stream, SPS/PPS on every IDR, bitrate/fps/GOP adjustable at runtime, `esp_h264_enc_force_idr()` since 1.3.7 (the esp-matter example pins 1.0.4, which lacks it).
- WebRTC only needs encoded frames + frame type + capture time, so files stand in for the camera until Step 35; the camera is placed early (Steps 35–37) so its limits shape audio, TURN, multi-viewer and Matter.
- Video encoding gets its own hands-on phase (Steps 23–29) right before the packetizer: YUV, transform + quantisation, motion, Exp-Golomb, an H.264 analyzer, an own I_PCM encoder, an encoder lab.
- Live view and recording at 1080p30 together = **one shared encode** fanned out by a frame bus (Matter's `ReferenceCount`), not two encodes. Cost: one bitrate for all, PLI keyframes land in the recording, pre-roll needs the encoder running.
- Extra viewers cost network, not encoder. esp-hosted's measured uplink: P4+C6 (2.4 GHz) UDP 50 / TCP 32 Mbit/s; P4+C5 (5 GHz) UDP 67 / TCP 23 Mbit/s. Remote multi-viewer is meant to go through an ecosystem SFU ("remote fan-out").

### Step 10 — TCP + minimal HTTP server
- Signaling must be reliable (an SDP missing one byte is useless), so it runs over **TCP**; media stays on UDP. On the camera, Matter's CASE session is that reliable channel.
- TCP vs UDP: a handshake and one socket per client (`listen` → `accept`); a **byte stream with no message boundaries** (one send may arrive as several reads, or several sends as one); loss is retransmitted in order; `recv() == 0` means the peer closed.
- No boundaries → every protocol on TCP needs **framing**. HTTP: headers end at `\r\n\r\n`, the body is exactly `Content-Length` bytes. The parser is incremental: feed fragments, get NeedMore / Complete / Error; leftover bytes belong to the next message.
- HTTP is plain text: request line (`GET /path HTTP/1.1`), `Name: value` headers (names case-insensitive), empty line, optional body; the response mirrors it with a status line.
- Sending can stall: `send()` may accept only part of the data. Keep the rest, watch the socket for **writable**, flush, then stop watching (an idle socket is always writable). Verified with a 30 MB file to a rate-limited client (checksums equal).
- Untrusted input again: header and body size limits, digits-only `Content-Length`, `..` rejected in paths, malformed request → 400.
- Small TCP details: `TCP_NODELAY` (no Nagle delay for small signaling messages); SIGPIPE avoided with `SO_NOSIGPIPE` (macOS) / `MSG_NOSIGNAL` (Linux); lwIP has no signals.
- Chrome opens a new TCP connection per request here (we answer `Connection: close`) and asks for `/favicon.ico` on its own. `/whoami` returns the client's address as the server saw it — the STUN idea over HTTP.
- The new code also compiles for the ESP32-P4 (same BSD calls on lwIP).

### Plan review — generic stack, Matter as an adapter
- The stack is a **generic WebRTC stack** with a standard PeerConnection-style API; it never includes Matter or ESP-IDF headers. Matter's spec is itself a thin wrapper around JSEP offer/answer (its candidate and ICE-server structs mirror the browser API), so each command maps to one generic call.
- The **Matter adapter** lives in the ESP application layer (`esp32/components/wr_matter`): cluster delegates translate commands to the generic API and back; session IDs, stream allocation and EndReason mapping stay there.
- "Matter-centric" = the stack has every capability a Matter camera needs, not Matter's names. The desktop WebSocket harness uses neutral JSON messages and exercises the same three flows.

### Step 11 — WebSocket (handshake, frames, masking)
- Where it fits: WebRTC does not define how offer, answer and candidates travel. WebSocket is our **test** signaling pipe (desktop, and on the P4 until the Matter adapter of Step 43 replaces it with Matter commands). It is not part of the stack.
- Why not plain HTTP: HTTP is request → response, so the server cannot speak first. A WebSocket is one TCP connection that stays open and carries **messages** in both directions at any time — what trickle ICE needs.
- It starts as HTTP: `GET` with `Upgrade: websocket`, `Connection: Upgrade`, `Sec-WebSocket-Version: 13`, `Sec-WebSocket-Key` (16 random bytes, Base64). The server answers `101 Switching Protocols` with `Sec-WebSocket-Accept = base64(SHA1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))`. That proves the server understood WebSocket; it is not security.
- After the 101 the same TCP connection carries **frames**: byte 0 = FIN + 3 reserved bits + 4-bit opcode; byte 1 = MASK bit + 7-bit length; length 126 → 16 more bits, 127 → 64 more bits; then a 4-byte mask key (if MASK); then the payload. This is the framing answer to "TCP has no boundaries" again.
- Opcodes: text 1, binary 2, continuation 0 (data) · close 8, ping 9, pong 10 (control: ≤ 125 bytes, never fragmented, may arrive between the fragments of a message).
- **Masking:** every client → server frame is XORed with a random 4-byte key; server → client frames are not. It protects old proxies from cache poisoning — it is not encryption (the key travels in the frame). A server must reject an unmasked client frame (close code 1002).
- Fragmentation: a message may be split — first frame carries the opcode with FIN=0, then continuation frames, the last with FIN=1. Chrome sent 100 kB as a single frame.
- Close handshake: a close frame (2-byte code + reason) is echoed, then TCP closes. Codes used: 1000 normal, 1002 protocol error, 1009 too big.
- Untrusted input again: the length is checked from the header alone (a frame claiming 4 GB is rejected before any payload arrives); reserved bits and unknown opcodes are rejected.
- Base64 by hand: 3 bytes → 4 characters of 6 bits each, `=` padding. Needed again for H.264 `sprop-parameter-sets` in SDP.
- `WebServer` (`src/ws/server.h`) wraps the Step 10 loop into a reusable class: a connection starts in HTTP mode and can switch to WebSocket mode; bytes that arrive right after the upgrade request are handed to the frame parser.

### Step 12 — Generic signaling (rooms, offer / answer / candidate)
- A signaling server is a **message pipe between two peers that cannot yet reach each other**. Three jobs: introduce the peers (the room name pairs them), relay messages both ways unchanged, report presence (`welcome`, `peer-joined`, `peer-left` — also when a peer vanishes without `bye`). It never reads the SDP and never carries media.
- WebRTC does not define signaling. Here it is JSON over WebSocket; on a Matter camera it is Matter commands over CASE. The messages map one to one: `offer` ↔ ProvideOffer/Offer · `answer` ↔ Answer/ProvideAnswer · `candidate` ↔ ProvideICECandidates/ICECandidates · `request-offer` ↔ SolicitOffer · `bye` ↔ EndSession/End.
- Signaling is also the **trust** channel: the SDP carries the ICE password and the DTLS certificate fingerprint, so whoever controls signaling decides who you really talk to. The test server has no authentication; Matter's CASE session provides it.
- The order of calls (JSEP): offerer `createOffer` → `setLocalDescription` → send; answerer `setRemoteDescription` → `createAnswer` → `setLocalDescription` → send; offerer `setRemoteDescription`. `signalingState`: `stable` → `have-local-offer` / `have-remote-offer` → `stable`.
- **Trickle ICE:** candidates go out as they are found, in parallel with offer/answer — a candidate often travels before the answer. A `null` candidate means gathering finished. The receiver must apply messages in order: a candidate must not reach `addIceCandidate` before the offer was applied (the page handles messages through one promise queue).
- Three ways to start, all working: viewer offers (`recvonly` offer, camera answers `sendonly`) · viewer sends `request-offer`, camera offers · camera offers on its own. Direction is negotiated: the answer is the offer's direction mirrored.
- Observed: with no ICE servers Chrome gathers only a `typ host` candidate with an mDNS `.local` name (the Matter in-home case); the selected path was host → host over UDP. SDP of 6151 bytes became a 6594-byte message: JSON escapes every line ending as `\r\n`.
- The server relays without a JSON parser: it peeks at `type` for the log and an allow-list, limits message size (64 kB), validates the room name, and allows two peers per room. A real JSON reader comes when the C++ peer must read the messages (Step 13).
- Test picture without a webcam: draw on a canvas, `canvas.captureStream(30)` gives a video track.

### Step 13 — SDP parser
- SDP is a **description**, not a running protocol: "the media I propose, the codecs I understand, and the keys you need to reach and trust me". Lines are `<letter>=<value>` ending in CRLF. Lines before the first `m=` describe the session; each `m=` starts a **media section** that owns the lines below it.
- `m=video 9 UDP/TLS/RTP/SAVPF 96 97 …`: kind, port, protocol, payload types **in order of preference**. Port 9 is a placeholder ("ask ICE"), port 0 means the section is rejected. `c=IN IP4 0.0.0.0` is a dummy too — real addresses come from candidates.
- What each layer takes from it: ICE → `a=ice-ufrag` / `a=ice-pwd` (Step 7's USERNAME and HMAC key) · DTLS → `a=fingerprint` (hash of the certificate; this is what ties the media keys to the signaling channel) and `a=setup` (actpass in offers; active = DTLS client) · RTP → `a=rtpmap` (payload type → codec/clock), `a=fmtp` (codec parameters), `a=rtcp-fb` (feedback the sender accepts: `nack`, `nack pli`, `transport-cc`), `a=extmap` (header extensions), `a=ssrc` (stream id in every RTP packet), `a=mid`, direction.
- `a=group:BUNDLE 0 1 2`: all listed sections share **one** ICE + DTLS transport; Chrome repeats the same ufrag, pwd and fingerprint in each. Credentials may also be written once at session level; the parser copies them down.
- Retransmission is its own payload type: `a=rtpmap:109 rtx/90000` + `a=fmtp:109 apt=108`, with its own SSRC paired by `a=ssrc-group:FID <media> <rtx>`.
- H.264 `profile-level-id` = 3 hex bytes: profile (42 Baseline, 4d Main, 64 High), constraint flags (e0 → Constrained Baseline), level (1f = 3.1). Chrome offers each profile twice: `packetization-mode=1` (fragments allowed) and `0`. Level 3.1 formally means ≤ 720p30 — to settle for the 1080p30 camera in Step 14 / on the P4.
- Direction is from the writer's point of view. A viewer's `recvonly` offer lists more H.264 variants than a camera's `sendonly` one (Chrome decodes more profiles than it encodes): 6151 vs 4759 bytes.
- A data channel is a media section too: `m=application 9 UDP/DTLS/SCTP webrtc-datachannel` + `a=sctp-port:5000`, no codecs.
- Parser design: typed fields for what the stack needs, every `a=` line also kept as written; untrusted input → size limit (64 kB), ≤ 16 media sections, bounded numbers, ICE length rules (ufrag ≥ 4, pwd ≥ 22), fingerprint must be valid hex of the right length; a known attribute with a broken value is an error with its line number. Accepts bare LF. No exceptions (`std::stoi` avoided).
- Tool: `./build/sdp_dump file` or `pbpaste | ./build/sdp_dump`. Fixture: `tests/data/chrome_offer.sdp` (audio + video + data channel).

### Step 14 — SDP answer and offer (+ ESP32 on-device checks)
- JSON reader (`src/core/json.*`, RFC 8259): recursive descent, depth limit 16, every escape including `\uXXXX` and surrogate pairs. Needed because the SDP arrives as a JSON string with `\r\n` escaped.
- **Answer rules** (RFC 3264 / RFC 8829 §5.3): the same media sections in the same order with the same `mid`s; reuse the **offer's** payload type numbers; pick codecs both sides support (H.264 must match profile *and* `packetization-mode`); keep each codec's `rtx` partner; mirror the direction (`recvonly` offer → `sendonly` answer); `actpass` → `active` (we become the DTLS client); a section we can't use goes back with port 0 and leaves the BUNDLE group; one ufrag/pwd/fingerprint for the whole bundle.
- **Our offer** (`create_offer`): payload types from 96, `a=setup:actpass`, extmap ids from 1, `a=rid hi send max-width=1920;max-height=1080;max-fps=30`. `check_answer` verifies Chrome's reply against what we offered.
- Chrome accepted both directions: it answered our offer and took our answer, ending in `signalingState stable`. Chrome **drops `a=rid` when there is no `a=simulcast`**, so a single rid means nothing to it (revisit at Steps 46/50).
- The fingerprint is a random placeholder until Step 19; Chrome accepts the SDP but DTLS would fail later. ICE credentials (`ice::random_credentials`): ufrag 4 chars (24 bits), pwd 24 chars (144 bits ≥ the 128 required).
- `apps/peer.cpp` is the test camera: web server + WebSocket end point + offer/answer logic in one process. On a Matter camera only the offer/answer logic stays; Matter carries the messages.
- **On the P4** (`esp32/unit_tests`, `esp32/peer`): all 64 unit tests pass on the board, and Chrome on the Mac reached `stable` against the board in both directions. Running on the board found what compiling never would: **PSRAM was off** (heap 383 KB → now 32 MB at 200 MHz) and the **flash was set to 2 MB** (the chip has 16 MB). Fixed in the board defaults; the old `sdkconfig` must be deleted for that to take effect.
- C6 bring-up sometimes fails (`Not able to connect with ESP-Hosted slave`); the C6 kept its uptime through the P4's reset pulse, likely because the ESP-Prog-2 is still attached. A retry loop covers it.
- Still open: H.264 level 3.1 (`42e01f`) formally means ≤ 720p30; a 1080p30 stream needs level 4.0 (`42e028`), to be settled when the encoder runs (Step 24+).

### Step 15 — Candidate gathering (host + srflx, trickled)
- A **candidate** is one address where a peer might be reachable. `host` = the address of a local interface (works on the same LAN: the Matter in-home case) · `srflx` = that same socket as the NAT shows it to the internet, learned from a STUN server (Steps 2–3) · `relay` = TURN (Step 32) · `prflx` = learned from an incoming check (Step 16). Every candidate has a **base**: the local socket it really sends from; a srflx candidate's base is its host candidate (`raddr`/`rport`).
- One line: `candidate:<foundation> 1 udp <priority> <ip> <port> typ host`. **Priority** = `type pref << 24 | local pref << 8 | (256 − component)`; host 126, prflx 110, srflx 100, relay 0, so host + local pref 65535 = 2130706431 (`0x7EFFFFFF`), the number in every browser's first candidate. **Foundation**: equal for alike candidates (same type, base IP, server).
- Gathering (`ice::Gatherer`): one UDP socket per IPv4 interface → host candidate at once; then a Binding Request per (base, STUN server), new ones paced every Ta = 50 ms, re-sent after 500/1000/2000 ms, given up after 4 sends. A reply equal to the base means no NAT: the srflx is redundant and dropped. The sockets stay open: ICE checks, DTLS and RTP will use the same ones.
- **Trickle** (RFC 8838): each candidate is sent as JSON (`candidate`, `sdpMid`, `sdpMLineIndex`, `usernameFragment`) the moment it is found, after the SDP it belongs to; a `null` candidate ends the list. With BUNDLE all candidates belong to the first media section.
- Seen: the moment Chrome gets our host candidate it goes to `checking` and sends STUN Binding Requests to it with USERNAME `<our ufrag>:<its ufrag>`, before the srflx even arrives. Chrome's own host candidate is an mDNS name (`<uuid>.local`, hides the LAN IP from web pages), but its checks arrive from the real address.
- ICE servers and transport policy (`all` / `relay`) are per session (`GatherConfig`), as Matter passes them; `relay` gives no candidates until TURN exists.
- Interfaces: `getifaddrs()` on macOS/Linux, `esp_netif` on the P4 (lwIP has none) — in the platform layer. IPv4 only for now.
- Bugs found: "end of candidates" went out before the srflx (now a test). **Only on the P4:** `%u` for `uint32_t` does not compile (it is `unsigned long` there), and the event loop failed with only timers and no sockets — ESP-IDF's `poll(nullptr, 0, t)` returns ENOENT where macOS just sleeps; in the loop since Step 1.
- On the P4: 74/74 unit tests; the board's host and srflx candidates reached Chrome in both offer directions and Chrome's checks arrived at the board. The app partition (1 MB) is 78 % full: enlarge before mbedTLS (Step 19).

### Step 16 — Connectivity checks
- Candidates are only guesses. ICE **tries** each (local, remote) **pair** with a STUN Binding Request; a pair works when a check succeeded in **both** directions.
- A check carries: USERNAME `<receiver's ufrag>:<sender's ufrag>` · PRIORITY (what the sender's address would be worth as a prflx candidate) · ICE-CONTROLLING or ICE-CONTROLLED with a 64-bit tie-breaker · MESSAGE-INTEGRITY keyed with the **receiver's** `ice-pwd` · FINGERPRINT. The answer carries XOR-MAPPED-ADDRESS and is signed with the same password. The password came through signaling, so a valid HMAC proves "this is the peer I negotiated with" — a stranger who finds the port gets 400/401, unsigned, and no pair.
- **Pair priority** `2^32·MIN(G,D) + 2·MAX(G,D) + (G>D)`, G = the controlling side's candidate priority: both agents compute the same number and try the best path first. States: Waiting → In-Progress → Succeeded / Failed (Frozen is not needed with one BUNDLE transport).
- **Pacing**: one new check per Ta = 50 ms. **Retransmission**: 500 ms doubling, 7 sends, fail after 39.5 s.
- **Triggered check**: a request that arrives on a pair makes us check that pair back at once.
- **Peer-reflexive**: a valid request from an unknown address is a new remote candidate (priority from its PRIORITY attribute). On a LAN this is the only way we reach Chrome: its host candidate is an mDNS name we do not resolve (no DNS on addresses the other side chose), but its checks come from the real address.
- **Roles**: offerer = controlling. Both the same → the larger tie-breaker wins, the loser gets `487 Role Conflict` and switches.
- When we offer, Chrome's checks arrive **before** its answer: they need only our password (already in our offer), so we answer at once and send our own once the answer brings Chrome's password.
- Seen with Chrome, on the Mac and on the P4 (round trip 6–9 ms over Wi-Fi): `iceConnectionState = connected` in both offer directions — Chrome needs only a working pair, even before we nominate. Right after, Chrome sends its DTLS ClientHello to our socket (first byte 22); nothing answers until Step 20.
- Tests: two of our agents on 127.0.0.1 in one process (both directions, prflx, role conflict, wrong password, stranger). The P4 test app now starts lwIP, so these run on the board too: 82/82.
- Not built yet: nomination (USE-CANDIDATE) and consent freshness — Step 17.

### CI (GitHub Actions)
- Three jobs on every push and pull request: desktop build + unit tests (macOS with `-Werror`, Ubuntu 24.04) · the unit tests under AddressSanitizer + UndefinedBehaviorSanitizer (the stack parses untrusted network input, so a memory error must fail the build) · a build of each ESP32-P4 app in Espressif's IDF image.
- The ESP apps build from a clean checkout: the Wi-Fi credentials file is optional, the SSID is then empty.
- CI proves "it builds and the logic is right", not "it works on the board": the poll() and PSRAM surprises of Steps 14–15 only showed on hardware. The on-device run stays a manual part of every step.
- First run: all jobs green — the Linux build (never compiled locally before) and the IDF image tag `release-v6.2` both hold.

### Step 17 — Nomination + consent freshness  (🎉 ICE complete)
- Several pairs may work; media must use exactly **one**, and both sides must agree. The **controlling** agent decides: it repeats its check on the best succeeded pair with the empty **USE-CANDIDATE** attribute; when that is answered the pair is nominated on both sides → **selected**. We wait 100 ms before nominating so a better pair can finish first (regular nomination).
- Controlled side: a request with USE-CANDIDATE nominates the pair once our own check on it has succeeded too. Chrome puts USE-CANDIDATE on its checks from the first one; the nominated pair with the highest priority wins.
- **Consent freshness** (RFC 7675): being connected is not permission forever. Every ~5 s (0.8–1.2×, randomised) one Binding Request on the selected pair, never retransmitted; each signed answer extends consent to now + 30 s; without one for 30 s we must stop sending → state failed. Requests *from* the peer do not count — only an answer proves it still wants our packets (this is what stops a camera being aimed at a victim's address). The same packets keep the NAT binding open.
- Agent state: new → checking → connected → failed. After selection ordinary checks stop; triggered ones continue.
- Seen from Chrome (`getStats`, same data as webrtc-internals): when Chrome controls, `nominated=true` at once; when we control, the pair shows `nominated=false` and turns `true` one second later, after our USE-CANDIDATE. Chrome said `connected` in both cases even before nomination.
- On the P4: 88/88 unit tests; 45-second calls stayed connected in both offer directions (past the 30 s consent window). Consent expiry itself is proven only in unit tests: in the harness a closed tab also closes the WebSocket, which ends the session first.
- Page: logs the ICE pair and its nominated flag; `?hold=45` keeps a scripted call open.

### Plan review — together or split
- The generic stack must run in two flavours from the same code: **together** (signaling and streaming in one program) and **split** (two programs or two chips joined by a link). Not a Matter feature: Matter is one implementation of the signaling interface among several.
- Espressif's KVS port does this with two plug-in slots (signaling, peer connection) and a **bridge** that fills the missing slot on each chip: P4 = bridge signaling + real peer connection, C6 = real signaling + bridge peer connection. We adopt that shape.
- Our addition is a separate **link** layer under the bridge (in-process, local socket, later SDIO/UART), so the transport can change and split mode runs in two terminals on the Mac. Their messages show what real hardware needs: a ready handshake (the P4 is asleep when the offer comes) and paged ICE servers (TURN credentials can exceed one SDIO message).
- Also possible with this shape: streamer on Linux (Raspberry Pi), signaling on an ESP32 wired to it, each with its own network.
- New Steps 17a (interfaces, `peer` becomes wiring) and 17b (bridge + link, two processes), before DTLS. B7 keeps the hardware part.
- The P4 has no hardware H.264 decoder (encode only; software decode is baseline at small sizes), so video **playback** on the P4 stays out of scope.

### Step 17a — PeerConnection API and the two parts
- **`pc::PeerConnection`** is the stack's public API with the browser's names (JSEP, RFC 8829): answerer `set_remote_description(offer)` → `create_answer` → `set_local_description`; offerer `create_offer` → `set_local_description` → … → `set_remote_description(answer)`; `add_ice_candidate` any time after the remote description. `signalingState`: stable → have-remote-offer / have-local-offer → stable.
- What the calls do inside: create_* builds the SDP with this connection's ICE credentials · `set_local_description` starts the ICE agent (offerer = controlling) · `set_remote_description` hands the peer's ufrag/pwd to the agent. One PeerConnection = one session = one set of credentials. Candidates that arrive before the agent exists are kept. No SDP munging: `set_local_description` takes exactly what create_* returned.
- **Two parts** (`pc/parts.h`): `Signaling` (talks to the outside world, a courier that never reads SDP) and `Streamer` (all WebRTC work). They exchange only `Message`s: offer, answer, candidate, end-of-candidates, request-offer, bye. `connect()` wires them in one program — the "together" flavour.
- `LocalStreamer` maps messages ↔ PeerConnection calls; `harness::WsSignaling` maps the page's JSON ↔ messages and reports a vanished viewer as bye. `apps/peer.cpp` is now wiring only and prints every message that crosses — exactly what a link will carry in Step 17b.
- STUN must be asked by the **streaming** side: the NAT mapping belongs to the socket that will carry media.
- Tests: two PeerConnections driven like a web page; two streamers back to back in all three flows; wrong call order refused. 96/96 on the Mac (also `-Werror`, ASan + UBSan) and on the P4; Chrome ↔ P4 ICE connected in both offer directions, as before the restructuring.

### Step 17b — Split: two programs, a link, bridges
- **Messages as bytes** (`pc/wire.h`): inside one program a message is a struct; across a wire both ends must agree on every byte and may be different machines. Layout: `version(1) type(1) fields`, integers big-endian, strings length-prefixed, everything bounded, leftover bytes are an error. Type numbers are part of the format: add, never renumber.
- **Link** (`link/link.h`): moves frames and knows nothing else — send, frame arrived, up, down. Two so far: in-process (frames delivered from the event loop, like a real wire) and TCP (`length(u32) | bytes` framing, because a byte stream has no message borders). The always-on side listens, the side that wakes up connects and retries.
- **Bridges** (`pc/bridge.h`): each real part gets a stand-in for the other, so neither knows its partner is elsewhere; the wiring is the same `connect()` as together. Two new messages stay inside the device: `ready` (streamer → signaling, each time the link comes up) and `ice-servers` (signaling → streamer: they come from the outside world, so signaling owns them).
- **Ready handshake**: a viewer may call while the streamer is not running (on hardware: asleep). The signaling side holds the offer and its candidates, calls a "wake the streamer" hook, and on `ready` sends the ICE servers, then what it held. Measured on the Mac: streamer started 5 s after the call → the offer waited 4.7 s, then ICE connected at once.
- A link drop does **not** end a call: media never used the link. If the viewer leaves meanwhile, ICE consent ends the session.
- Programs: `./build/signaling` (page + WebSocket, no WebRTC in it, prints sizes only) and `./build/streamer` (no web server, no JSON); `peer` stays the together flavour. P4 app `esp32/streamer`.
- Proven: two terminals on the Mac in all three flows · **signaling on the Mac (ARM), streamer on the P4 (RISC-V) over Wi-Fi** in both offer directions — the byte format holds between two different machines.
- The TCP link is plain text and carries the ICE passwords: default bind 127.0.0.1; `--link-bind 0.0.0.0` only on a trusted LAN. Missing for real use: TLS, pairing, discovery, heartbeat.
- 105 tests on the Mac (also `-Werror`, ASan + UBSan) and on the P4, including a call over a TCP link on the board's own loopback.

### Second board — ESP32-P4 + C5 Core Board
- The C5 arrived with empty flash (`invalid header: 0xffffffff`); built and flashed esp-hosted slave 2.13.1 for it (SDIO). C5: dual-band Wi-Fi 6, 8 MB PSRAM.
- Board files are now selected per build (`-DWR_BOARD=…`, own build folder and `sdkconfig.<board>`). SDIO pins differ per board; wrong ones show as `sdmmc_init_ocr … 0x107`. This board: CMD51 CLK50 D0–D3 49,48,53,52, reset 54 (the Function-EV map fails).
- Verified on it: 105 unit tests, ICE connected with Chrome in both offer directions, and the split (signaling on the Mac). Lesson of the day: "the board is unreachable" was the Mac having moved to another network — compare the two IP addresses first.
- Seen: ping times between 9 and 690 ms on this board; Wi-Fi power saving on the C5 is the suspect (Step 40).

### Plan review — Matter companion chip
- Product idea: sell the Matter + signaling side as a chip (ESP32-C5); any WebRTC camera becomes a Matter camera by implementing the link messages. The link protocol becomes a public interface; our streamer is the reference implementation, and `./build/signaling` / `./build/streamer` double as a conformance harness and a reference device.
- Decisions: wired by default with **UART** first (SDIO = replacing the camera's Wi-Fi module, a redesign; TCP + TLS = firmware-only retrofit and development) · a chunking layer on top of any wire · **snapshots over the LAN with a one-time key handed over the wire**, UART as fallback · Push AV needs only UART: the camera uploads, creates the upload key itself, and pre-roll conflicts with sleep.
- TCP alone is neither encrypted nor authenticated; a wireless link needs TLS, pairing, discovery and a heartbeat. It must stay open and recover by itself; a lost "bye" is caught by ICE consent, a lost session end by a session list after reconnect.
- SDIO is 10–100× faster than UART (4 data lines, a clock up to 50 MHz, blocks with CRC) and is required when video passes through the link; UART is enough for signaling and Push AV control.
- Details and open questions: section *Product direction: a Matter companion chip* under Structure.

### Step 18 — One port, four protocols
- **Why**: a call uses one socket pair for everything (BUNDLE + rtcp-mux), so a NAT is opened once. No port number tells STUN, DTLS, SRTP and SRTCP apart any more.
- **How** (`ice/demux.h`, RFC 7983): the first byte. 0–3 STUN · 20–63 DTLS (the record's content type) · 128–191 RTP or RTCP (the version bits `10`). RTP and RTCP differ in the second byte: 192–223 is an RTCP packet type (RFC 5761), which is why RTP never uses payload types 64–95. Too short for its protocol = unknown.
- **The agent is the door** (`ice/agent.h`), because it owns the sockets:
  - in: STUN stays with the checks; DTLS, RTP and RTCP go up through `on_data`, but only from an address that passed a signed check (it sent a request signed with our password, or answered ours). A stranger on the port is dropped before any later layer sees a byte.
  - out: `send()` is the only way out for DTLS and media. It uses the selected pair and refuses without one, without fresh consent (RFC 7675), or for bytes that would look like STUN at the other end. The consent rule now lives in one place.
- **"Proven", not "selected"**: Chrome sends its DTLS ClientHello the moment *its* check succeeded, before our side has selected the pair — seen on the Mac and on the P4. Accepting only from the selected pair would drop it and cost a retransmission (RFC 8445 §12.2: be prepared to receive on any candidate).
- Seen in the log: Chrome's ClientHello comes as two packets (1200 + 263 bytes, it is too big for one) with record version DTLS 1.0, and is repeated because nothing answers before Step 20. Chrome starts DTLS only when we offer (`peer --call`; on the board `idf.py -DWR_PEER_CALL=ON build`).
- This step only sorts and guards. Nothing parses or answers DTLS, RTP or RTCP yet.
- 114 Track A tests (202 with the recorder's) on the Mac (also `-Werror`, ASan + UBSan) and on the P4 + C5; Chrome → P4: ClientHello routed, ICE connected.

### Step 19 — Certificate and fingerprint (mbedTLS arrives)
- **The problem**: a DTLS handshake gives a secure channel to *whoever answered*. On the web a certificate authority vouches for a server; a camera on a home network has no domain and no authority.
- **WebRTC's answer** (RFC 8122, RFC 8827 §6.5): each peer makes its own certificate and signs it itself; the SHA-256 of the certificate goes into the SDP (`a=fingerprint:sha-256 …`); in the handshake each side hashes the certificate it is shown and compares. All trust comes from the SDP, so signaling must be protected and the SDP never changed on the way. Names and dates in the certificate mean nothing here.
- **Certificate** (`dtls/certificate.h`): ECDSA P-256 key pair (RFC 8827 requires P-256; RSA-2048 would take seconds on a microcontroller), X.509 v3, random serial, `CN=CoreRTC`, basic constraints "not a CA", signed with SHA-256. 306–308 bytes of DER. Made in 6 ms on the Mac, 33 ms on the P4. One per device, shared by its sessions.
- **Fingerprint** = SHA-256 over the DER bytes, signature included; one changed bit changes it. Replaces the random placeholder in `a=fingerprint`.
- **mbedTLS 4.1.1** — the version ESP-IDF 6.2 ships; the desktop build downloads the same release and checks its SHA-256. In 4.x the algorithms are only reachable through the **PSA Crypto API**: keys are made inside the library and used by id. Our key has no EXPORT permission — nothing can read the private key back (a test proves it).
- The library sits in `wr_base`, so the CMAF recorder can use it without the WebRTC stack. ESP options in `esp32/mbedtls.defaults` (certificate writing, DTLS, DTLS-SRTP); desktop options in `cmake/mbedtls_user_config.h`.
- No clock on the P4 yet (it says 1970): such a certificate gets a fixed validity 2025–2054. Peers compare the fingerprint, not the dates.
- Checked against an independent implementation: OpenSSL prints the same fingerprint and accepts the signature (`./build/dtls_cert`, then `openssl x509 … -fingerprint -sha256`).
- 212 tests (Mac with `-Werror` and ASan + UBSan; P4 + C5); the board's offer to Chrome carries its real fingerprint. Chrome only checks it in the handshake (Step 20).

### Step 20 — DTLS handshake (🎉 DTLS connected)
- **Roles** come from `a=setup` (RFC 8842): the offerer says `actpass`, the answerer picks. Our answer says `active` → we are the DTLS client; when Chrome answers our offer it picks `active` → we are the server. The PeerConnection starts DTLS the moment the ICE agent selects a pair (`pc/peer_connection.cpp`); a ClientHello that arrives earlier is held (at most 8).
- **The flights** (RFC 6347), seen in our log and named record by record by `dtls::describe_datagram()`:
  1. ClientHello → 2. HelloVerifyRequest (cookie) → 3. ClientHello + cookie → 4. ServerHello, Certificate, ServerKeyExchange, CertificateRequest, ServerHelloDone → 5. Certificate, ClientKeyExchange, CertificateVerify, ChangeCipherSpec, Finished → 6. ChangeCipherSpec, Finished.
  - **Cookie**: the server answers a first ClientHello with a 60-byte HelloVerifyRequest and keeps no state. The cookie is a timestamp + HMAC over the client's address with a server secret, so the server checks the copy without remembering it. Stops a spoofed address from making the server send its big flight to a victim. Chrome as server never asks for one.
  - **ECDHE** (X25519 or P-256): each side sends a public key, both compute the same pre-master; it is never sent. PRF → 48-byte master secret (extended master secret, RFC 7627: bound to the hash of the whole handshake).
  - **Signatures** (ServerKeyExchange, CertificateVerify): each side signs with its certificate's key → proves it holds the key of the certificate whose SHA-256 was in the SDP.
  - **Finished** = PRF(master, "client/server finished", hash of all messages), 12 bytes, the first encrypted message → proves both ends computed the same keys and saw the same messages.
- **Trust**: Mbed TLS cannot check a self-signed certificate, so authmode is "optional" and our verify callback compares its SHA-256 with the SDP's `a=fingerprint`; a mismatch ends the handshake with `access_denied`. Chrome requires a client certificate.
- **Agreed**: DTLS 1.2, ECDHE-ECDSA-AES128-GCM-SHA256 (0xC02B), SRTP profile AES128_CM_HMAC_SHA1_80 (`use_srtp`, RFC 5764). Chrome also offers DTLS 1.3 and an ML-KEM key share; its ClientHello is ~1440 bytes, sent as 1200 + the rest. Without `use_srtp` Chrome says "connected" but sends no media, so we refuse such a connection.
- **Retransmission** (RFC 6347 §4.2.4): no flight is acknowledged; the side waiting for an answer resends its whole last flight after 1 s, doubling up to 60 s. The timer is our event loop's.
- **Found on the way**: the agent set the consent deadline *after* telling the PeerConnection a pair was selected, so the first ClientHello was refused (`NoConsent`); a junk record before the ClientHello killed the server (now only ClientHellos pass until it answers); Mbed TLS needs the key policy "ECDSA with any hash" for its deterministic ECDSA.
- Seen with Chrome: `connectionState = connected` in both directions. Mac: 7 ms as client, 11 ms as server. P4 + C5: 271 ms as client, 221 ms as server (ECDSA signing and X25519 in software). About 21 kB RAM per DTLS session.
- 231 tests (Mac with `-Werror` and ASan + UBSan; P4 + C5): handshake, wrong fingerprint, lost flights, timeout, junk, close_notify, PeerConnection in both roles.

### Step 21 — SRTP keys from the handshake
- **What DTLS hands to SRTP**: four values, two per direction. `PRF(master secret, "EXTRACTOR-dtls_srtp", client_random + server_random)` gives 60 bytes, split as **client key 16 | server key 16 | client salt 14 | server salt 14** (RFC 5764 §4.2). The end in the DTLS **client** role sends with the client pair, the server sends with the server pair, and each decrypts with the other's pair. Which end sent the SDP offer does not matter. These are SRTP *master* key and salt: Step 22 derives the session keys from them.
- **The TLS 1.2 PRF by hand** (`dtls/prf.h`, RFC 5246 §5): P_SHA256 is a chain of HMAC-SHA256, `A(0) = label + seed`, `A(i) = HMAC(secret, A(i-1))`, piece i = `HMAC(secret, A(i) + label + seed)`, then all pieces joined and cut. The secret is only the HMAC key, so the output can be any length: that is how 48 bytes become 60. One function makes every secret of TLS 1.2. Only the label and seed change: "extended master secret" (pre-master → 48-byte master), "key expansion" (record keys), "client/server finished" (12 bytes), "EXTRACTOR-dtls_srtp" (60 bytes for SRTP).
- **Worked example** (test `srtp_export_known_values`, values from Python's hmac): master = `00 01 … 2f`, client_random = 32 × `c1`, server_random = 32 × `5e`; label + seed = 19 + 64 = 83 bytes.
  - A(1) = `229b265f3c884b7c994ffa7dc6b7ae041ae262dca5b0db7176994d5d319676aa`
  - piece 1 = HMAC(master, A(1) + label + seed) = `38abefce71aad5286cd827071122583f` `909b6d96f761d9ec4d2b8e49f9595fa8` → **client key, server key**
  - A(2) = `71575418eebda8f6ea9b82e7e1b967602274ac0e02135e44b9924d0a7d9faa33`
  - piece 2 = `965d93ee1ae7bf623b8d7414f6d6` `5766a612353da936d8065dfbb54d` `a30d26b8` → **client salt, server salt**, last 4 bytes dropped
  - One changed bit in the master secret gives a client key of `1ac70ac5…`: nothing in common.
- **Trap: the order of the randoms.** "key expansion" uses server_random + client_random, but the exporter uses client_random + server_random. With the wrong order both ends still get keys that look fine, and nothing decrypts.
- **Where the keys come from** (`dtls/srtp_keys.h`, `dtls/transport.cpp`): Mbed TLS's export-keys callback gives the 48-byte master secret and both randoms. On the client it fires right after ClientKeyExchange, *before* the Finished messages are checked. So the transport keeps the master secret, makes the SRTP keys only once the handshake has finished (fingerprint and Finished both checked), then wipes the master secret. A failed handshake leaves no keys and no master secret. Keys are wiped when the transport fails or is destroyed. The log shows both moments, and every connection prints a 4-byte check value so the two ends can be compared without printing keys.
- **Not used: `mbedtls_ssl_export_keying_material`.** Right after a DTLS handshake, on the side that sent the last flight, it reads `ssl->transform` while that pointer is still empty, and crashes. Reading the library's source found it. HMAC-SHA256 (`crypto/hmac.h`) is ours, built on our SHA-256, and wipes its key copies.
- **Checked against implementations that share no code with ours:**
  1. a published P_SHA256 test vector (100 bytes);
  2. Mbed TLS's own PRF, 180 combinations of secret length, output length and label;
  3. Python's hmac module (the example above);
  4. **OpenSSL 3.5** as the other end, in both roles (`./build/dtls_keys`, with `-use_srtp SRTP_AES128_CM_SHA1_80 -keymatexport EXTRACTOR-dtls_srtp -keymatexportlen 60`): its "Keying material" line is our "all 60 bytes" line;
  5. **Chrome**: its first SRTCP packets (a 22-byte receiver report = 8 bytes + E flag and index 4 + tag 10) carry HMAC-SHA1 tags. With our keys, put through the SRTCP key derivation (RFC 3711 §4.3, labels 3–5), all 6 tags matched, in both roles. A wrong key gives a mismatch. This used a piece of Step 22 early, as a probe outside the stack.
- OpenSSL as server also sends a NewSessionTicket (handshake type 4); Chrome does not. `describe_datagram` names it now.
- **Review lessons**: two tests passed for the wrong reason. The "failed handshake" test failed before any master secret existed, so it proved nothing about the wipe; now the server rejects the client after the client has made the master secret. The "lost flights" test dropped a repeated ClientHello, not the Finished flight, because it counted packets; now it picks them by content. Proof: removing the wipe from the failure path makes the test fail. Two key copies were also left in memory (the check value's growing buffer, a long HMAC key's hash); both are wiped now.
- P4 + C5 with Chrome, both roles: connected, keys made, handshake 269 ms as client and 241 ms as server.
- 246 tests (Mac with `-Werror` and ASan + UBSan; P4); the recorder-only build passes its 88.

### Step 22 — SRTP and SRTCP by hand
- **From four values to packets.** Each direction's master key + master salt (Step 21) goes through the **KDF** (key derivation function, RFC 3711 §4.3) and becomes six session values: encryption key 16, auth key 20, salt 14 for RTP (labels 0, 1, 2) and the same for RTCP (labels 3, 4, 5). The KDF is AES counter mode encrypting nothing: AES key = master key, input = master salt with the label XORed into byte 7, plus `00 00`. Different labels → unrelated keys. The master key is never used on a packet.
- **AES-CM** (`srtp/session_keys.h`): `keystream = AES(IV) | AES(IV+1) | …`, `ciphertext = payload ⊕ keystream`. Decrypting is the same operation; no padding. The **IV** (initialization vector) is not secret but must never repeat under one key: `IV = salt ⊕ SSRC ⊕ packet index` (§4.1.1), so streams and packets never share a keystream. Its last 16 bits are zero: room for the block counter. AES itself comes from Mbed TLS (`crypto/aes.h`, the raw ECB block function; on the P4 the AES hardware); the counter mode is ours.
- **Packet** (`srtp/srtp.h`): `header (readable) | payload (encrypted) | 10-byte tag`, tag = HMAC-SHA1(auth key, header + ciphertext + ROC), first 80 bits. The receiver checks the tag **before** decrypting, compares in constant time, and a refused packet changes nothing. HMAC is prepared once per session (the ipad/opad SHA-1 states), saving two SHA-1 blocks per packet.
- **Worked example** (client pair from the Step 21 example: key `38abefce…583f`, salt `965d93ee…f6d6`): enc key `a8913c409cb4234c92771d2cdc7d7023`, auth key `795b56b5d17008e4ff9defa024c95f5d3a1b9892`, salt `efda463056c086888eef991b60bd`. RTP `80601234000000aacafebabe` + "hello": IV `efda46309c3e3c368eef991b72890000`, keystream `c7194acb65`, ciphertext `af7c26a70a`, tag `520e95b37c26efa404d3` → 27-byte SRTP packet. Python + OpenSSL and our `srtp::Sender` give the same bytes.
- **ROC** (`srtp/replay.h`): SEQ is 16 bits and wraps every ~3 min at 1080p30, so the index is 48 bits: ROC · 65536 + SEQ. The ROC is never sent; both ends work it out (Appendix A: take ROC − 1, ROC or ROC + 1, whichever is closest) and the tag covers it, so a wrong guess fails the tag instead of decrypting garbage. A test shows why senders start SEQ below 32768: a sender starting at 65535 whose first packet is lost makes the receiver guess ROC 0 for a ROC 1 packet, and the stream is lost.
- **Replay window**: the receiver remembers the last 1024 indices (a ring of bits) and drops copies and anything older; the window moves only after the tag matched. Our **sender** refuses any index it has used: with a different payload one keystream would cover two packets (`c1 ⊕ c2 = p1 ⊕ p2`, shown in a test). That is stricter than libsrtp (`allow_repeat_tx`, which libwebrtc uses for NACK without RTX); we will retransmit over RTX (Step 33).
- **SRTCP**: RTCP has no sequence number, so a 31-bit index is **sent**, after an E flag; the first 8 bytes stay readable; +14 bytes. RFC 3711 starts the index at 0; libsrtp 2.x (and Chrome) at 1.
- Per-SSRC state is created only for protected (sender) or authenticated (receiver) packets, at most 32 SSRCs per table: forged packets leave nothing behind.
- **PeerConnection**: keys are made the moment DTLS connects and wiped when it fails, closes or `close()` is called; incoming RTP/RTCP goes through `Receiver`, out through `send_rtp` / `send_rtcp`; first packets and first refusals are logged, the rest counted (`srtp_stats()`).
- **Checked against implementations that share no code with ours**: RFC 3711 B.2 (the 1 MB AES-CM keystream) and B.3 (KDF); libsrtp's own validation packets (`srtp_driver.c`), RTP and SRTCP, byte for byte; Mbed TLS's AES-CTR against our counter mode; Chrome's SRTCP packets captured in Step 21. On the P4 and the Mac, Chrome's SRTCP **authenticates** in the stack in both DTLS roles. Its empty receiver reports are all header, so they prove the auth key, not the cipher key (the log says "nothing to decrypt"); the cipher keys are proven by the libsrtp vectors. Not done: exchanging packets with a locally built libsrtp (blocked by the permission check).
- **Found on the way**:
  - one buffer for received and sent packets broke when a receive callback answered at once (a NACK or PLI handler will): ASan showed a use-after-free; now one buffer per direction, with a test.
  - **lwIP keeps only 6 datagrams per UDP socket** (`CONFIG_LWIP_UDP_RECVMBOX_SIZE`): 50 packets sent before the loop ran arrived as 6 on the P4. Senders must pace (Step 31); receiving media on the P4 (Step 39, B2) will need a bigger queue.
  - a backslash at the end of a `//` comment continues the comment onto the next line: GCC warns (`-Wcomment`), clang did not.
  - the review found three tests weaker than their names (one passed because ICE did not exist yet, not because of the keys) and wrong claims about libsrtp and WebRTC retransmission; all fixed, and each strengthened test was shown to fail when the code it guards is removed.
- **Speed**: Mac 13 700 packets/s protected + unprotected (1212 bytes). P4: 940/s; per 1200-byte packet AES-CM 226 µs (hardware, but 256-byte chunks per call) and HMAC-SHA1 238 µs (our SHA-1). Protect alone ≈ 0.5 ms → 4 Mbit/s (~400 packets/s) costs ~20 % of a core. Targets for Step 37: the P4's SHA hardware, one AES call per packet.
- 272 tests (Mac with `-Werror` and ASan + UBSan; P4); the recorder-only build passes its 88; P4 + C5 with Chrome: DTLS 268 ms (client) / 217 ms (server), SRTCP authenticated, nothing dropped.

### Split — the link protocol builds without the stack
- **Where the project can be cut**, from the `#include` graph (each folder uses only the layers under it):
  - standalone today, pure functions on bytes: `srtp` (needs bytes, AES, SHA-1), `sdp`, the `stun` message codec, the CMAF recorder;
  - standalone with our event loop as runtime: `dtls` (socket-agnostic: bytes in, bytes out, four SRTP values), `ice` (owns its sockets), `http` + `ws`;
  - the integrator, not meant to stand alone: `pc` (PeerConnection).
- **The one join that was wrong**: the link protocol, which a signaling chip or another vendor's camera must be able to speak alone, pulled in the whole stack. `pc/wire.h → pc/parts.h → pc/peer_connection.h → dtls, ice, sdp, srtp, Mbed TLS`, only to get a few plain structs. And `type_name(MessageType)` lived in the streamer's source file, so any program that logged a message name linked the PeerConnection.
- **The cut**: `pc/messages.h` (SdpType, SessionDescription, IceCandidate, MessageType, Message) and `ice/servers.h` (StunServer, TransportPolicy) hold plain data and include nothing from the stack; `type_name` moved to `pc/messages.cpp`. Same type names as before, so no code that uses them changed; behaviour and the bytes on the link are the same.
- **Two libraries**, defined before `wr` so they cannot link it by accident (the recorder's pattern): `wr_link` (messages, wire format, bridges, links → `wr_base`) and `wr_signaling` (HTTP, WebSocket, the WebSocket signaling part → `wr_link`). `wr` links both. The `signaling` program links `wr_signaling` only: if its side uses the stack again, the link fails.
- **Measured**: `build/signaling` went from 3 550 984 to 847 368 bytes (−76 %); its symbol table has no PeerConnection, DTLS, ICE, SRTP, SDP, STUN or Mbed TLS symbol. One small function in the wrong file had cost 2.7 MB.
- Lesson: a header that only *declares* plain data can still chain a program to everything its neighbours include, and one function defined in the wrong `.cpp` chains it at link time. "Standalone" has to be checked by a program that links only the part.
- On the ESP32 it is still one component (`wr`); splitting it the same way belongs to the step that builds the signaling chip's app (B7).
- Verified: 272 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88; split mode on the Mac with Chrome in both offer directions; Chrome → P4 peer.

### Step 23 — Raw video by hand: YUV 4:2:0
- **A raw frame** (`video/frame.h`) is three planes: Y (brightness) one byte per pixel; U and V (colour differences, Cb and Cr) one byte per 2×2 block. 4:2:0 = 4 Y + 1 U + 1 V per 4 pixels = 1.5 bytes per pixel, half of RGB, before any compression. 1080p30 raw = 1920 × 1080 × 1.5 × 30 = 746 Mbit/s; a 4 Mbit/s stream is ~187× smaller: the gap Steps 24–29 explain. Odd sizes round the colour planes up.
- **RGB → YUV** (`video/color.h`), ITU-R BT.601, limited range (Y 16–235, U/V 16–240, 128 = no colour): `Y = 16 + (65.481 R + 128.553 G + 24.966 B)/255`, U and V likewise. Grey (R = G = B) has U = V = 128 exactly: all its information is in Y. Full range (0–255, JPEG) mixed with limited range is the "washed out / crushed blacks" bug.
- **The common integer formula is not exact**: `66, 129, 25 … >> 8` rounds the coefficients to 1/256 and puts Y one code off on 4 of the 8 colour bars (cyan 169, green 144, magenta 107, red 82). With 16-bit coefficients (`16829, 33039, 6416 … >> 16`) all eight match the standard's published values; the U and V rows sum to 0, so grey stays exactly 128. Round trip RGB → YUV → RGB: at most 2 levels off.
- **Chroma subsampling** = one colour per 2×2 block, the average of its four pixels. Worked example (red, orange / white, blue): each pixel keeps its own Y (81, 146, 235, 41), the block gets one U, V (128, 167), and decoded all four share one pink tint: what 4:2:0 throws away. Real pictures are smooth, so it is almost invisible; sharp coloured edges show it.
- **Layouts** (`video/layout.h`): the same samples in different orders. I420 / yuv420p (Y | U | V), YV12 (Y | V | U), NV12 (Y | UVUV…), and the ESP32-P4 encoder's **O_UYY_E_VYY**: line 1 `U Y Y U Y Y …`, line 2 `V Y Y V Y Y …` (checked against ESP-IDF's `examples/peripherals/h264`). A wrong layout never fails: it shows wrong colours. U/V swapped turns red ↔ blue and yellow ↔ cyan while white, black and grey stay right.
- **Test pattern** (`video/pattern.h`): 8 colour bars, a grey ramp, an orange box moving 4 px per frame, a 4-digit frame counter: the video source for Steps 24–28 and, converted to O_UYY_E_VYY, a way to test the P4's hardware encoder before the camera is connected.
- `./build/yuv_pattern out.yuv` writes raw frames back to back: no header, so the player must be told everything (`ffplay -f rawvideo -pixel_format yuv420p -video_size 640x360 -framerate 30 out.yuv`).
- **Checked with ffmpeg 9.1** (installed with Homebrew): ffprobe reads 90 frames; ffplay plays them; ffmpeg's own rgb24 → yuv420p with 2×2 box averaging (`-sws_flags area+accurate_rnd`) gives identical U and V for all 115 200 samples and identical Y for 230 160 of 230 400. The 240 others are all one grey level, RGB 39, exact Y 49.494: ours 49, ffmpeg 50. ffmpeg's default chroma filter is wider than 2×2, so its colour differs at edges: a filter choice, not a BT.601 difference.
- In the product our code never touches pixels: sensor (Bayer RAW10) → P4 ISP → YUV 4:2:0 in O_UYY_E_VYY → hardware H.264 encoder, passed by pointer; the browser converts back to RGB.
- New library `wr_video` (links only `wr_base`): encoders, analyzers and the recorder can use it without the stack.
- 282 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88.

### Step 24 — Spatial compression: the 4×4 transform and QP
- **The transform** (`video/transform.h`): H.264's 4×4 integer core transform, `W = Cf · X · Cfᵀ` with rows (1 1 1 1), (2 1 −1 −2), (1 −1 −1 1), (1 −2 2 −1). The rows are orthogonal but not of equal length (4, 10, 4, 10); that scaling is folded into the quantiser, so the transform needs only adds and shifts. Integer, so encoder and decoder rebuild exactly the same pixels (no drift, unlike floating-point DCT). Implemented as butterflies; a test checks them against the matrix.
- **What it does**: it moves a block's energy into a few numbers. A flat block becomes one DC value and 15 zeros; smooth blocks keep a few low-frequency values; only edges and texture need high frequencies.
- **Quantisation is where the information is lost**: `level = sign · ((|W| · MF + f) >> (15 + QP/6))`. The step size doubles every 6 QP (QP 0–51). `f = 2^qbits/3` is a **dead zone**: values up to 2/3 of a step become 0 rather than 1/2, because zeros are cheap to send. Dequantise: `level · V · 2^(QP/6)`; inverse transform per §8.5.12.2 with `(x + 32) >> 6`. MF and V tables from the standard; a test checks that V matches the published Qstep · PF · 64.
- **The edge block** (x 146, y 146): pixels `146 146 16 16` come back as `144 108 36 0` at QP 51. Too few levels remain to describe a sharp edge, so it rings and smears. The grey ramp bands into 4 steps at QP 51: a smooth gradient becomes a staircase.
- **Results** (frame 42, 640×360, size estimated from Exp-Golomb lengths, not real CAVLC):

  | QP | estimate | vs raw | PSNR Y |
  |---|---|---|---|
  | 10 | 353 kbit | 7.8:1 | 63.5 dB |
  | 20 | 280 kbit | 9.9:1 | 51.1 dB |
  | 30 | 220 kbit | 12.6:1 | 41.5 dB |
  | 40 | 158 kbit | 17.5:1 | 34.3 dB |
  | 51 | 103 kbit | 26.8:1 | 22.4 dB |

- **Compared with x264** (intra only, baseline, same QPs): 20 / 18 / 16 / 14 kbit at 60.1 / 54.4 / 44.5 / 32.3 dB, i.e. 10–14× fewer bits and ~10 dB better. The difference is **prediction**: x264 codes each block as the difference from its neighbours, which is mostly zero; we code pixel − 128. The transform alone gives ~10:1; prediction (within the frame, then across frames in Step 25) gives the rest.
- Chroma uses a lower QP from Table 8-15 (chroma_qp): the eye notices colour blur less, but chroma is already subsampled.
- `./build/transform_lab --qp 20,30,40` writes the rebuilt frames as .yuv and .ppm files, plus 8× zooms of one block, and prints the table; `--block X Y` prints one block through every stage.
- **On the P4 none of this runs in our code**: the hardware H.264 encoder does transform, quantisation, prediction and entropy coding in silicon. Step 24 explains its settings: QP min/max, rate control (moving along the table above), blockiness at low bitrate, banding in smooth areas.
- Bugs found: UBSan flagged `level << (QP/6)` for negative levels (left shift of a negative number is undefined before C++20): now a multiplication. The flat-block test first assumed an error of at most half a step; the dead zone allows 2/3.
- Open: one P4 run stopped after `pc_srtp_media_flows_when_the_camera_is_the_dtls_server`, and one Mac run had 1 failure during a concurrent ASan build; neither reproduced in 6 Mac + 4 P4 runs. Test output is kept from now on, to name the test if it happens again.
- 294 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88. `transform_lab` links only `wr_video` and `wr_base`.

### Step 25 — Temporal compression: motion search, I and P frames
- **The idea** (`video/motion.h`): frame 2 is mostly frame 1 again, so send how to build it from frame 1. For each 16×16 macroblock, search the previous frame for the most similar area (lowest **SAD**, sum of absolute differences); the **motion vector** says where it is, the **residual** (block − prediction) goes through Step 24's transform and quantiser, and is mostly zeros. The decoder copies and adds; it never searches: encoding is expensive, decoding cheap (the P4 searches in hardware).
- **Full search** ±16 px = 1089 candidates per macroblock. (0, 0) is tried first and only a strictly better vector replaces it, so still and flat areas keep the zero vector. Vectors may point outside the picture (edge pixels repeat, as in H.264). Chroma uses half the vector; an odd vector averages two chroma samples.
- **Sending a vector**: as the difference from the median of the left, above and above-right neighbours' vectors (H.264 §8.4.1.3, simplified), in quarter pixels as H.264 counts them. A **skipped** macroblock (vector = predictor, no residual) costs about 1 bit.
- **The rule that matters most: predict from what the decoder has.** `encode_frame()` builds its next reference with `decode_frame()`, the receiver's own function; a test checks an independent decoder loop rebuilds the encoder's frames byte for byte. An encoder that predicts from the original frame drifts: its quantisation errors are never corrected (`--drift`: −0.6 dB over 9 frames at QP 28, worse at higher QP; a test at QP 36). That is also why H.264's inverse transform is integer and exactly specified.
- **Frame types**: I (alone), P (from the previous decoded frame), B (from earlier and later frames: reordering = latency, so WebRTC sends none), **IDR** (nothing after it refers back: the only place to join or recover), **GOP** (I-frame to I-frame).
- **Results** (640×360 pattern, QP 28, GOP 10, sizes estimated as in Step 24): I-frame ~230 kbit at 44.2 dB; P-frame ~6.5 kbit (**2.8 %** of an I-frame), ~90 % of macroblocks skipped, 44.3–44.7 dB. Whole sequence 96:1 against raw (all-I: 12:1), 865 kbit/s. The I-frames are most of the bitrate: keyframes make bitrate spikes.
- **A lost macroblock** (`--drop 0 2 6`, a block of the I-frame on the box, concealed as grey): wrong in every P-frame until frame 10, the next I-frame, which clears it. It stayed in place while the box moved: the box's flat orange inside predicts best with (0, 0). Errors follow the vectors, not the objects (the same thing in textured video). A block lost in a still area (`--drop 3 10 6`) does no visible damage: **concealment** (copy the same place from the previous frame) hides it. Hence NACK (resend fast) and PLI (ask for a keyframe, slow and big).
- **Vector map**: (−4, 0) at the box's edges, (0, 0) elsewhere; around the counter digit that changed, random vectors: new content matches nothing, so the search takes the least bad.
- Simplified against H.264: one whole-pixel vector per 16×16 macroblock (H.264: partitions down to 4×4, quarter-pixel, up to 16 reference frames), no intra prediction and no intra macroblocks in P-frames, size estimates, no deblocking.
- `./build/motion_lab out` prints the per-frame table and writes the decoded video, the vector map, prediction and residual pictures; `--drop F COL ROW` and `--drift` add the damaged and drifting videos.
- Speed: the first lab run took 65 s (Debug build, every pixel coordinate clamped); a fast path for blocks inside the picture and stopping a candidate once it is worse than the best brought it to 9 s.
- On the P4 the hardware encoder does the search; Step 25 explains its GOP setting, keyframe bitrate spikes, "force IDR" on PLI, and smears after loss.
- 304 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88. `motion_lab` links only `wr_video` and `wr_base`.

### Step 26 — Bit reader and Exp-Golomb
- **H.264 is a bit stream**: header fields have no fixed width and do not line up with bytes; only NAL units start and end on byte boundaries. Each field in the standard's syntax tables (§7.3) has a descriptor: `u(n)` (n bits, most significant first), `f(n)` (fixed value), `ue(v)` / `se(v)` (Exp-Golomb), `te(v)` (truncated). Parsing = following the table in order; earlier fields decide which fields come next.
- **Exp-Golomb** (§9.1): to write k, n zeros then k + 1 in binary (n + 1 digits); to read, count the zeros. 0 → `1`, 1 → `010`, 7 → `0001000`, 255 → 17 bits; length 2⌊log₂(k+1)⌋ + 1. No length field, no separator: small values (the usual case in headers) cost 1–3 bits, and one wrong bit misreads everything after it. `se(v)` maps 0, 1, −1, 2, −2 … onto 0, 1, 2, 3, 4 …; `te(v)` with range 1 is a single inverted bit.
- `h264/bits.h`: `BitReader` (u, ue, se, te, more_rbsp_data, rbsp_trailing_bits) and `BitWriter` (for Step 28's encoder). **Untrusted input**: reading past the end, a code cut off, or 32+ leading zeros (longer than any legal code) returns 0 and sets a sticky error: parse a whole header, then check `ok()` once. The writer refuses 2³²−1 and −2³¹ instead of wrapping.
- **A real SPS read by hand** (x264, `-profile:v baseline`, 640×360): profile_idc 66 + constraint_set0 and 1 = Constrained Baseline; level_idc 30; pic_order_cnt_type 2 (decode order = display order: no B-frames); max_num_ref_frames 3; 40 × 23 macroblocks = 640×368, frame_crop_bottom_offset 4 → 8 rows cropped = 640×360. Everything that matters in 67 bits. Pictures are whole macroblocks; cropping hides the rest. Its first three bytes `42 c0 1e` are SDP's `profile-level-id`.
- **RBSP**: the reader works on the NAL payload without emulation-prevention bytes (an encoder puts `03` after any `00 00`, so no start code appears inside a NAL unit; x264's SPS already has one in its VUI). Removing them is Step 27. An RBSP ends with a 1 bit and zeros to the byte boundary; zero bytes after it are allowed.
- The code lengths match `video::exp_golomb_bits()`, the estimate Steps 24–25 used. Real coefficients use CAVLC (Baseline, the only option there) or CABAC (Main/High, ~10–15 % smaller, much more complex); headers use Exp-Golomb in every profile.
- `src/h264` is in `wr_base` (desktop and ESP32): the CMAF recorder reads SPS fields in Step 27 without a new dependency.
- `./build/bits_lab ue|se <values>` prints codes bit by bit; `read <hex> <fields>` reads fields from bytes; `sps <file.h264>` reads a real SPS field by field.
- 313 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88 (now compiling `h264/bits.cpp`). Tests against Tables 9-2 and 9-3, round trips up to the largest values, corrupt and cut-off data, and the x264 SPS (checked with ffprobe).

### Step 27 — H.264 analyzer: NAL units, SPS, PPS, slice headers, frames
- **The layers**: file → start codes (`00 00 01` / `00 00 00 01`) → NAL units (1-byte header: forbidden bit, nal_ref_idc, type) → emulation prevention removed → RBSP → fields read with Step 26's reader. Types: SPS 7, PPS 8, IDR slice 5, other slice 1, SEI 6, AUD 9. nal_ref_idc 0 = nobody refers to this unit: it may be dropped.
- **Emulation prevention**: an encoder puts `03` after every `00 00` followed by 00–03, so no start code appears inside a unit; the reader removes them before reading any field (x264's SPS has 2, a 1080p IDR 1). `h264/nal.h` does both directions (escaping for Step 28's encoder; a unit ending in 00 gets a 03 appended).
- **SPS** (`h264/sps.h`, all of §7.3.2.1.1 and the VUI): profile (Constrained Baseline = 66 + constraint_set1, what every WebRTC endpoint supports; Main adds B-frames and CABAC; High adds the 8×8 transform), level (macroblocks per second: 3.1 ≈ 720p30, 4.0 ≈ 1080p30), SDP's profile-level-id = SPS bytes 1–3. Size in whole macroblocks, then cropped: 1080p is coded as 1088; the crop unit depends on the chroma format (4:2:0: 2 rows, 4:2:2: 1 row, so the 10-bit 4:2:2 file crops 8 units). Frame rate = time_scale / (2 × num_units_in_tick): H.264 counts fields, which is why ffprobe reports 60 for a 30 fps raw stream.
- **PPS** (`h264/pps.h`): CAVLC or CABAC, pic_init_qp, default reference counts, deblocking control, 8×8 transform, FMO read past. **Slice header** (`h264/slice.h`, all of §7.3.3): needs its PPS and that PPS's SPS (even field widths come from the SPS), so a decoder cannot read a slice without them: why a late viewer waits for a keyframe with SPS + PPS.
- **Decoding order ≠ display order**: with B-frames the later P is sent first (sent `IPBBPBBPBBPB`, shown `IBBPBBPBBPBP`); each picture carries its **POC**. All three POC types implemented; type 0 sends only low bits and recovers the wrap; type 2 = display order is decoding order = no B-frames (WebRTC's choice: each B-frame adds a frame of delay). MMCO 5 not applied to the POC.
- **Access units** (`h264/access_unit.h`): an AUD/SPS/PPS/SEI after a slice, or a slice whose header shows another picture (§7.4.1.2.4: frame_num, PPS, IDR, POC fields, reference or not), starts the next frame. Keyframe = a frame with an IDR slice; x264 sends `SPS PPS IDR` (plus an SEI with its settings on the first).
- **Checked against ffprobe** on four x264 streams (tests/data, embedded on the P4): Constrained Baseline 3.0 320×180, Main 1.3 320×240 with B-frames (CABAC), High 4.0 1080p, High 4:2:2 10-bit 1080p. Every frame size, keyframe flag, display order, profile, level and size matches. QP 30 / 32 on every slice where x264 was told so. In CABAC streams the bits after each slice header are all 1 (cabac_alignment_one_bit) in all 14 slices: every header field was read at exactly the right width. x264's B-pyramid makes 3 of 7 B-frames references.
- **Untrusted input**: every cut-off length and 300 randomly damaged streams give errors, never crashes (also under ASan + UBSan); loops in the header syntax are bounded; a slice whose PPS has not been seen is reported, not guessed.
- **For WebRTC**: needed every frame from Step 29 on: NAL boundaries and types (packetiser: single unit, STAP-A, FU-A), keyframe detection (PLI), SPS/PPS caching (resend before an IDR), the real profile-level-id against SDP's. POC, QP and the VUI serve diagnostics and the recorder. Nothing is decoded: the browser decodes.
- **Open for Steps 30–31**: `analyze()` starts fresh on each buffer (right for a file). Camera frames arrive one at a time and SPS/PPS only with keyframes, so the live path needs a parser that keeps `ParameterSets` across frames.
- One scanner: `h264::split_annex_b()` behaves like the recorder's `mp4::split_annex_b()` (trailing zeros belong to the next start code) and also gives each unit's offset and start-code length; the recorder can wrap it.
- `./build/h264_info file.h264` prints the stream (profile, level, size, cropping, frame rate, entropy coder) and one line per frame (type, bytes, QP, frame_num, POC, units); `--nals` lists every unit with its emulation-prevention bytes.
- 323 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88 (now compiling all of `src/h264`).

### Step 28 — Our own H.264 encoder: I_PCM and skipped macroblocks
- **The standard specifies the decoder, not the encoder**: any stream that parses legally and stays inside its declared level is H.264. The smallest one: SPS + PPS + slice header, then per macroblock `mb_type` = I_PCM, alignment bits and the 384 raw bytes (16×16 Y, 8×8 U, 8×8 V). Prediction, transform, quantisation and entropy coding are all optional compression; x264 and the P4's hardware encoder make better choices in the same syntax. I_PCM is the escape hatch every real encoder keeps.
- **Writing = parsing backwards** (`h264/pcm_encoder.h`): `write_sps()` / `write_pps()` use Step 26's `BitWriter`, field by field in §7.3 order, with the same conditional fields as Step 27's parsers; `annex_b_unit()` adds the NAL header, emulation prevention and a start code. Tests write, parse back and compare every field.
- **What `PcmEncoder` writes**: Constrained Baseline (profile 66, constraint flags 0 and 1), POC type 2 (display order = decoding order), 4-bit frame_num (resets at IDR, wraps), VUI with the frame rate and `max_num_reorder_frames = 0` ("never hold a frame back", which libwebrtc writes into every SPS it sends). Keyframe = `SPS PPS IDR`, every macroblock I_PCM (`mb_type` 25); idr_pic_id alternates so two IDRs in a row stay distinct. P-frame: `mb_skip_run` for unchanged macroblocks, I_PCM (`mb_type` 30 in a P slice) for changed ones, a final skip run.
- **Lossless needs deblocking off**: the filter smooths block edges after decoding, I_PCM neighbours included; `disable_deblocking_filter_idc = 1` in every slice makes the output exactly the input. The same lesson as Step 25: the encoder has to model the decoder's whole pipeline. P_Skip copies along the *predicted* vector; here every neighbour is I_PCM, so it is always (0, 0), and a real encoder must compute it exactly as the decoder does.
- **Skipping is real compression**: on the test pattern 230 of 240 macroblocks are unchanged and a still frame costs under 16 bytes: 320×180 at 30 fps is 1.7 Mbit/s against 20.7 raw (12:1). On moving video (ffmpeg's testsrc2) only 2:1; the rest is Steps 24–25's work.
- **Levels are a promise about resources** (Table A-1: macroblocks per second, frame size, bitrate): `level_for()` picks the lowest level that fits, using the worst-case I_PCM bitrate. Raw video needs huge levels: 320×180 → 3.2, 640×360 → 5.0, 720p and up fit none (the SPS then claims 5.2). In WebRTC the level is in SDP's profile-level-id, and a browser may refuse more than it agreed to.
- **Emulation prevention is busy here**: raw pixels contain `00 00` constantly; an all-black picture needs about one `03` per two bytes.
- **Checked with ffmpeg's decoder: byte-identical output, zero warnings** in 7 cases: test pattern, 640×360, 200×120 (cropped right and bottom), all-IDR, no skipping, real video, 16×16 with a 17-frame GOP (frame_num wraps). ffprobe: Constrained Baseline, the right level and size, keyframes where we put them. The unit tests decode with their own small decoder through Step 27's parser and compare every pixel.
- **The handover point**: on the P4 the camera (sensor + ISP + hardware encoder) replaces Step 23's pattern and this encoder; everything from "H.264 frames" on (Step 27's parser, RTP, SRTP) is the same code either way. On the Mac, this is the known-good video source for the RTP steps.
- `./build/h264_encode out.h264` (`--size WxH --frames N --fps F --keyint N --no-skip --input file.yuv --yuv-out src.yuv`) prints one line per frame; `ffmpeg -i out.h264 -f rawvideo -pix_fmt yuv420p dec.yuv && cmp dec.yuv src.yuv` checks it.
- 330 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88. `pcm_encoder.cpp` is in `wr_base`; `h264_encode` links `wr_video`.

### Step 29 — Encoder lab: which settings suit real-time video
- **The lab** (`./build/encoder_lab`): one 10-second 1080p30 clip encoded by x264 (through ffmpeg) 23 times, one setting changed at a time; every result read back with Step 27's analyzer, scored with ffmpeg's PSNR filter. The clip is made from ffmpeg's built-in sources (same everywhere): a still, textured scene (a fractal) with sensor noise, and from 4 s to 7 s a picture crossing it. testsrc2 alone is flat colour and compresses unrealistically well. Files and per-frame CSVs in `build/encoder_lab_out/`. x264 varies about 1 % between runs (threads).
- **`h264/stats.h`** (in `wr_base`): average bitrate and the busiest 1-second window, keyframe size against the other frames, frames the decoder holds back (from decoding vs display order), and **RTP packets per frame** by RFC 6184: a NAL unit up to the payload limit goes whole (or shares a **STAP-A**: 1 byte + 2-byte size per unit), a larger one goes in **FU-A** fragments of limit − 2 bytes carrying size − 1 bytes. Limit 1178 = 1200-byte packets − 12 (RTP header) − 10 (SRTP tag). `h264_info` prints these too (`--payload N`).
- **A. Rate control**: CQP and CRF let the bitrate follow the content (busiest second ~3 × the average); ABR gets the average right and still sends **34 Mbit/s in one second**; only **CBR with a buffer** (VBV) keeps the busiest second near the target (4.6 at 4 Mbit/s). A network sees each second, not the average. CBR's price: bits wasted on still scenes, too few for motion (worst frame 34.8 dB against CRF's 36.6).
- **Keyframes**: with CBR and a 1 s buffer an IDR is 130–160 KB, ~10 × a P-frame, **~136 packets at once**, ~0.3 s of a 4 Mbit/s link. Hence pacing (Step 31) and rate-limited PLI (Step 33). **F. The buffer caps it**: 1 s → 250 ms → 2 frames → 1 frame gives largest IDR 154 → 75 → 23 → 17 KB, worst frame 34.8 → 31.8 → 29.1 → 27.6 dB: the blurry keyframe that sharpens again, the familiar look after a PLI. (x264 also undershoots oddly with 67–250 ms buffers: 1.0–1.3 Mbit/s.)
- **B. GOP**: all-IDR at 4 Mbit/s = 28.7 dB, any GOP ≥ 1 s ≈ 37 dB: temporal compression is worth ~8 dB. 2 s and 4 s are almost the same size; the GOP really sets how long a joiner or a viewer after loss waits. Answer: long GOP (Matter: 4 s) + keyframe on demand. **Intra refresh** removes the spike (largest frame after the first 28 KB, not 158 KB, same quality) but leaves no IDR to join at; the P4 does not offer it.
- **C. Profiles** (same CRF, no B-frames): Main ~15 % smaller than Baseline (CABAC); High no better on this clip. The P4 is Baseline only: that is the price. **D. B-frames**: ~10 % smaller, decoder holds back 1 (2 B-frames) or 2 (3, pyramid) frames, plus the encoder's own wait: not worth it in real time.
- **E. Slices**: one slice per frame → ~99 % of packets are FU-A fragments, one loss ruins the frame. x264's `slice-max-size=1178` → **0 % fragments**, 130 slices per IDR, bitrate within 1 %: every packet decodes alone, a loss damages one strip. Whether the P4 can do this: Step 35.
- **Chosen start for the P4 at 1080p30** (Step 37): Constrained Baseline, level 4.0; CBR 4 Mbit/s (later driven by congestion control); GOP 120 + `force_idr()` on PLI; no B-frames; pacing from the first video step; plan for keyframes of 100+ packets. The P4 has no buffer-size control (only `qp_min` / `qp_max`): its keyframe sizes and slices are measured in Step 35.
- 336 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88. Tests check FU-A and STAP-A limits byte for byte, the x264 streams (the first keyframe: SPS + PPS + SEI in one STAP-A, the IDR in 3 FU-As), B-frame hold-back, and Step 28's encoder, whose sizes are known exactly. `encoder_lab` links only `wr_base`.

### Step 30a — Media plumbing: frames, the frame bus, sources, `post()`
- Step 30 split in two: 30a moves frames (this), 30b turns them into RTP packets. Frames pass through 30a unchanged.
- **A camera is two worlds**: capture and encoding produce a frame every 33 ms whatever happens; the network loop must answer packets and timers within milliseconds. 30a is the boundary: what crosses it (an immutable frame), how (`post()`), and what happens when one side falls behind (drop pictures, never frames).
- **`Frame`** (`media/frame.h`, new shared library `wr_media`, links only `wr_base`): Annex B bytes, keyframe flag, **capture time** in µs (one 90 kHz RTP tick is 11 µs; RTP timestamps, A/V sync and the recorder's timeline all come from it), picture number, and its NAL ranges found once (RTP and MP4 both format from them). Shared as `shared_ptr<const Frame>`: immutable, never copied; each viewer's own SRTP key is why nobody may encrypt in place.
- **`FrameBus`**: one frame to every sink. First sink attached starts the source, last detached stops it (the count is Matter's ReferenceCount); keyframe requests from all sinks go through it to the one source. A sink may detach itself or another during `on_frame()`. A sink must never block: `on_frame()` runs on the thread of every socket.
- **`MediaSource`** (start, stop, `request_keyframe()`, `set_bitrate()`): `FileSource` plays an `.h264` on loop timers, scheduled from the start time so it does not drift, and skips ahead to the next keyframe when asked. `EncoderSource` runs Step 28's encoder in its own thread, built like the camera task of Step 37: capture time, picture, encode, `post()`. The camera becomes a third source with the same interface.
- **`EventLoop::post()`**: the one thread-safe call into the single-threaded loop; callbacks run on the loop thread in order. A sleeping `poll()` wakes only for sockets, so the loop owns a UDP socket on 127.0.0.1 connected to itself (the self-pipe trick, with a socket because lwIP polls sockets, not pipes); one wake byte in flight at most (lwIP queues 6 datagrams). **Platform**: `now_us()`, `start_thread(name, stack, priority, fn)` (ESP-IDF: `esp_pthread_set_cfg` first; the 3 KB pthread default is too small for an encoder).
- **Drop pictures, not frames**: past `max_in_flight` (default 4) the encoder thread drops the next picture before encoding it. The encoder never sees it, so the stream stays valid (it stutters); dropping an encoded frame would break every frame until the next keyframe. (First written to force a keyframe after each drop; that reasoning was wrong and was corrected.)
- **`media_lab`** (6 s scene): viewer B joins at 1 s, asks for a keyframe, gets one 20 ms later (picture 30, not at the 2 s schedule). A sink blocking 100 ms per frame raises the delay to every viewer from ~9 ms to 388 ms and makes the encoder drop 20 pictures; viewer B's file has gaps in its picture numbers and ffmpeg decodes it with no warnings. The last sink leaves, the source stops. The ~9 ms delay is drawing + encoding the picture (Debug build); the file source hands frames over in 0.01 ms.
- **Bugs the tests found**: (1) a race in the first `post()`: it created the wake socket on first use, while the loop could already sleep in a `poll()` not watching it, so the post waited for the 5 s fail-safe timer. The socket is now made in `run()` before the first `poll()` (one socket per running loop; lwIP allows 10). A test posting only while the loop sleeps fails without the fix. (2) On the P4 only: `std::this_thread::get_id()` aborts in `app_main` (not a pthread); the tests use a `thread_local` marker instead.
- **Testing threads**: order and counts, not timing; a fail-safe timer in every loop; a one-off ThreadSanitizer build (no races in the tests or `media_lab`).
- 347 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88. The P4's free heap after the run is 160 bytes lower than in Step 29: the one-time pthread set-up.

### Step 30b — RTP and the H.264 packetiser
- **RTP header** (`rtp/rtp.h`, RFC 3550 §5.1), 12 bytes, each field for a UDP problem: sequence number (loss, reordering, NACK; half of SRTP's index, never reused), timestamp (when the picture was taken, 90 kHz, the same for every packet of a frame; from the frame's capture time, so uneven sending does not distort it), marker (last packet of the frame: decode now), SSRC (which stream; SRTP state is per SSRC), payload type (the SDP's number, 96). Random starts (sequence below 32768 for SRTP's first index estimate). Counters wrap: serial-number comparison, 65535 → 0 is not loss. Parsing handles CSRCs, extension, padding.
- **Packetiser** (`rtp/h264_packetizer.h`, RFC 6184 mode 1): single NAL unit (start codes dropped: RTP frames the packets), **STAP-A** `78 | size unit | size unit …` (SPS + PPS before every keyframe; NRI = the largest of the units'), **FU-A** `7c | S E type | piece` (the NAL header byte is not sent: NRI in the indicator, type in the FU header; the receiver rebuilds it). Exact limits: 1178 whole, 1179 two FU-As, 1176 alone (a STAP-A's 3 bytes would not fit). AUDs are not sent. It copies nothing: a payload is a list of pieces, its own few bytes plus ranges of the shared frame.
- **Depacketiser** (`rtp/h264_depacketizer.h`): rebuilds frames as Annex B; a sequence gap marks the frame incomplete; an FU-A unit missing any piece is dropped, never passed on half-built (SPS, PPS and other slices survive); a lost marker leaves the frame open until a new timestamp, then it is dropped and counted. Received packets are untrusted: lengths checked, 3000 damaged and random packets under ASan, frames capped at 4 MB (a sender that never ends a frame cannot fill memory).
- **`VideoSender`** (`rtp/video_sender.h`): one viewer, a `FrameSink`; own SSRC, sequence, timestamps and SRTP keys. **Encrypt while copying**: `srtp::AesCmStream` (one keystream across pieces; `aes_cm_xor` now built on it) and `Sender::protect_rtp_gather()` read each piece once from the frame and write ciphertext into the packet. Identical bytes to copy + `protect_rtp()`; the shared frame is never written.
- **Measured, P4**, per 1200-byte packet: plain 93 000/s, SRTP two passes 2 126/s, one pass 2 134/s (~20 Mbit/s). The copy costs ~10 µs, the crypto ~480 µs (AES-CM 239 + HMAC-SHA1 238, as in Step 22): saving the copy changes nothing measurable. One 4 Mbit/s viewer ≈ 420 packets/s ≈ 20 % of one core for SRTP. For Step 37: release build, check the AES hardware is really used (239 µs per 1200 bytes is slow for hardware), the SHA hardware for HMAC, fewer packets. One pass stays the default: as fast, and frames stay untouched. (Mac: ~40 000/s either way.)
- **Checked**: packet counts equal Step 29's `count_rtp_packets()` (written separately) on every frame of 4 streams + 300 random frames at 3 limits; round trip packetise → `.pcap` → read → decrypt → depacketise gives identical NAL units for our encoder (90 frames, 596 packets), x264 1080p and the lab's 300-frame clip (9190 packets); one pass = two passes byte for byte and decrypts with Step 22's `Receiver` to the plain packets; sequence and timestamp wrap; loss of first, middle, last FU-A piece and of the marker.
- **`rtp_pcap`** writes frames as RTP (or SRTP) in a `.pcap` (raw IPv4 + UDP 5004, IP header checksum, UDP checksum 0), reads it back and checks every frame; `--rebuilt` writes the depacketized stream (ffplay plays it). Overhead +1.2 % at 1178-byte payloads, +2.8 % at 500. Wireshark: Decode As UDP 5004 → RTP, H.264 dynamic payload type 96 (not installed here; checked with our own reader and the bytes).
- 359 tests (Mac with `-Werror` and ASan + UBSan; P4); recorder-only 88.

### Step 31 — Pacing, and Chrome plays our video
- 🎉 **Chrome plays video from our camera**: from the Mac (our encoder at 30 fps, 0 lost, 0 freezes; an x264 640×360 file) and from the **ESP32-P4 over Wi-Fi**. Both negotiation directions: Chrome offers (we use its payload type, 108) or we offer (ours, 96). Checked with headless Chrome: the page's scripted mode logs Chrome's own inbound stats and a snapshot of the decoded video (Step 23's test pattern with its frame counter, from the Mac and from the P4).
- **The whole path**: source → frame bus → `VideoSender` → `Pacer` → `PeerConnection::send_rtp` (SRTP as each packet leaves) → ICE pair. `LocalStreamer` starts video when the connection is "connected" (ICE path + DTLS keys) and detaches on failure, close or hang-up; the source stops when no sink is left. `PeerConnection::send_parameters()`: the payload type the ANSWER kept and the SSRC our own SDP announced (a wrong one and the receiver drops everything). Keyframe on join only when joining a running stream: the first sink starts the source, which begins with one (asking anyway made the file source skip ten frames).
- **`rtp::Pacer`**: a leaky bucket (libwebrtc's IntervalBudget idea). The budget grows with time at the pacing rate, packets leave every 5 ms while it is positive (one may overdraw), and it is capped at one interval so a pause cannot be saved up and spent as a burst. Never holds a packet past 2 s (the rate rises instead); a full 4 MB queue drops and counts. The first version reset the budget for every packet that met an empty queue: the sender hands over a frame packet by packet, so nothing was ever paced, and the burst metric (per call, not per time window) hid it. Bursts are now measured per 5 ms window, paced or not.
- **Pacing on real Wi-Fi decides whether video appears at all** (P4 + C5 board, 320×180 at ~15 fps, 14 s calls, repeated):

  | Pacing | 2.4 GHz: refused by the socket / lost / frames decoded | 5 GHz |
  |---|---|---|
  | off | 17–29 / 35–51 / **0** (every keyframe lost a piece) | 0 / 0 / all |
  | 10 Mbit/s | 0–5 / 2–51 / ~60, then stuck | 0 / 0 / all |
  | 5 Mbit/s (default) | 0 / 0–2 / all | 0 / 0 / all |
  | 2.5 Mbit/s | 0 / 0 / all | — |

  Slower pacing costs delay: a 92 kB keyframe waits ~150 ms at 5, ~300 ms at 2.5. A camera cannot choose its user's band: pace for crowded 2.4 GHz. On the Mac's loopback paced and unpaced looked the same; only the hardware showed it. Even unpaced the P4 sends at most ~8 packets per 5 ms (SRTP costs ~0.5 ms per packet), still too fast for 2.4 GHz.
- **P4-only bugs**: (1) a 64 kB buffer in a `peer_main` branch that never ran overflowed the 16 kB main task at boot (the compiler reserves it anyway); now on the heap. (2) The encoder thread (priority 5, CPU 0, ~65 ms per picture, never sleeping) starved the loop: nothing was sent, the watchdog fired. Now priority 1, pinned to CPU 1 (`start_thread` takes a core), 1 ms yield per picture. (3) In CMake `if(OFF)` is false: "pacing off" silently ran at the default; compared as a string now. (4) `uint32_t` is `long` on RISC-V: a `%u` the Mac accepted broke the ESP build.
- **Still missing, visible in the results**: one lost packet freezes the video until the next keyframe (no PLI/NACK yet: Steps 33–34). Our software encoder manages ~15 fps on the P4 (Debug build); the hardware encoder replaces it in Steps 35–37, with a 4 Mbit/s stream that will lean much harder on pacing and on SRTP per packet.
- `peer`: `--video pattern|FILE.h264`, `--pace MBIT/S`, `--no-pace`, a report every second (frames, packets, kbit/s, pacer queue, longest wait, biggest burst, socket refusals, encoder time). Board: `idf.py -DWR_PEER_PACE=2.5|OFF build`. `call.html`: fps, keyframes, loss, jitter, freezes, codec; snapshot in scripted runs.
- 365 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88. `tests/test_video_send.cpp`: pacer rate and order, pacing off, the 2 s limit, queue full; send parameters both ways; the whole path in one process (file source → streamer → ICE/DTLS/SRTP → viewer → identical frames → hang-up stops the source).

### Step 32 — RTCP: reports both ways, and the round-trip time
- **RTCP** (`rtp/rtcp.h`, RFC 3550 §6) carries reports about the media, on the RTP port (rtcp-mux: second byte 200–207) as SRTCP. Several packets travel as one **compound** datagram that starts with an SR or RR; each says its length in 32-bit words minus one. Types met: **SR** (sender report), **RR** (receiver report; Chrome as a viewer, SSRC 1), **SDES** CNAME (groups one sender's audio and video; the name in `a=ssrc:… cname:`), **BYE**, and feedback (PLI, FIR, NACK, TWCC, REMB) parsed and counted for Steps 33, 34 and B1. Writers for SR, RR, SDES, BYE, PLI and NACK (PID + 16-bit mask); one parser for the whole datagram, strict (RFC 3550 A.2: one bad length drops it all, padding only on the last packet).
- **The SR ties two clocks together**: NTP time (64 bits since 1900) and the RTP time at the same instant, plus packets and payload bytes sent. Both are read from one steady clock (`platform::now_us`, which also stamps frames; NTP = steady + a calendar offset measured once), so they advance together (checked: within one 90 kHz tick). The receiver can then place any packet's timestamp in real time: lip sync (Step 40). Counts are of packets that really left the pacer. Before any RTP has gone out, an empty RR instead (not yet a "sender"). Interval 1 s like libwebrtc (RFC 8834 allows it), randomised 0.5–1.5× (RFC 3550 §6.3.1), the first after half an interval; SR + SDES + BYE on hang-up.
- **RTT without synchronised clocks**: the viewer echoes the middle 32 bits of our SR's NTP time (LSR) and how long it held it (DLSR); RTT = arrival − LSR − DLSR, all in OUR clock, 1/65536 s units, unsigned 32-bit arithmetic (right across the wrap). LSR = 0: no SR seen yet. Live, Chrome's first RR came before our first SR: "RTT unknown".
- **The receiver's side** (`rtp/receive_stats.h`, RFC 3550 A.1, A.3, A.8; for talk-back in Step 39): sequence numbers extended with a wrap count; lost = expected − received, **signed** (duplicates can push it below zero), fraction over the last interval only, ×256; jitter = running average of the change in transit time, gain 1/16, fixed point with 4 fraction bits; updated only on a new timestamp (as libwebrtc does), else the pacer's spacing inside a frame would count as jitter.
- **Measured** (`rtp::RtcpReporter` in `LocalStreamer`, one per stream; `peer` prints it every second; `call.html` shows Chrome's `remote-outbound-rtp`, our SRs as Chrome read them):

  | | Mac loopback | P4 + C5, 5 GHz Wi-Fi |
  |---|---|---|
  | RTT | 0.35–0.5 ms | 7.5–57 ms (usually ~9–38) |
  | loss Chrome reports | 0 | 0 |
  | jitter Chrome reports | 4–8 ms | 10–27 ms |

  The jitter is mostly ours: the RTP timestamp is the capture time and the software encoder (~65 ms per picture on the P4) sends unevenly after it. Wi-Fi RTT spreads widely: resend timers and bitrate control must cope with the spread, not the average. Chrome sends RTCP ~3× per second, with REMB (its bandwidth estimate) though we never negotiated it. The board's NTP reads 1970 (no SNTP): fine for RTT and lip sync, which compare our own times only.
- 379 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88. `tests/test_rtcp.cpp`: every writer byte for byte against hand-worked bytes; Chrome's empty RR from Step 21; a compound packet in order; malformed packets and every truncation; loss across the sequence wrap and negative loss; jitter exactly 0 then 56; LSR/DLSR; the reporter (RR first, then SR, the two clocks together, RTT, feedback counts, BYE once); camera and viewer through ICE/DTLS/SRTCP: RTT, no loss, each SR's packet count = what the viewer had when it arrived, CNAME from our SDP, BYE received.

### Step 33 — Keyframe requests: PLI and FIR, and when not to obey
- **Why**: every P-frame builds on the one before; one lost packet breaks the picture until the next keyframe, a whole GOP away (2 s here, 4–10 s on cameras). The receiver asks in RTCP feedback: **PLI** (RFC 4585 §6.3.1, PSFB FMT 1: "picture lost"; the sender decides, for H.264 a keyframe) or **FIR** (RFC 5104 §4.3.1, PSFB FMT 4: "send a keyframe"; its FCI names the stream and carries a sequence number: the same number again is the same request resent, not a new one). We list `a=rtcp-fb:<pt> nack pli` and `ccm fir` (not plain `nack`: Step 34); the answer keeps what both list.
- **Chrome sends PLI whether or not it was negotiated** (also with no rtcp-fb in either SDP), and NACK as well when it made the offer. Leaving them out of the SDP switches nothing off; `peer --no-pli` ignores them on our side to compare.
- **`rtp::KeyframeRequests`**, one per viewer, between the reporter and `FrameBus::request_keyframe()`. A keyframe is ~10× a P-frame: obeying every request on a lossy link means more keyframes, more loss, more requests. Three rules: (1) **already coming**: passed on, not yet sent → absorbed; (2) **stale**: arrives before our last keyframe could have reached the viewer (its last packet leaves the pacer, from the queue ahead of it at the pacing rate, + one RTT from Step 32) → that keyframe answers it; (3) **at most one per 300 ms** (libwebrtc's minimum): a request in between is deferred, and dropped only if any keyframe left meanwhile. A source that never answers is given up on after 2 s. Every keyframe passing the sender is reported, asked for or not, so another viewer's keyframe or the GOP's own counts. The join request (a running stream) takes the same path. Several viewers (Step 42): each limits its own; the source turns two requests before its next picture into one keyframe.
- **Measured** (`--gop 300 --drop N`: loss on purpose, after the pacer, counted in our SR):

  | | Mac, 20 s, 1 loss in 200 | P4 over 5 GHz Wi-Fi |
  |---|---|---|
  | we obey PLI | ~185 frames decoded, 4 freezes, 12.7 s frozen, Chrome sent 5 PLI | each request answered by a keyframe 149–202 ms later |
  | we ignore PLI | 5 frames decoded, frozen for good, Chrome sent 50 PLI | 0 frames decoded, 87 PLI |
  | our answer | 24–38 ms (the next picture at 30 fps) | 150–200 ms (software encoder ~65 ms/picture) |

  **Chrome waits ~3 s without a decodable frame before its first PLI** (every loss in the timeline: PLI 2–4 s later), then repeats every ~200–400 ms. Most of a freeze is the receiver's wait, not our reaction: PLI is the last resort, repairing a single lost packet is NACK's job (Step 34). An 80-packet I_PCM keyframe arrives whole only (0.995)^80 ≈ 67 % of the time at 0.5 % loss. On the P4 the RTT jumped from ~10 ms to 450–770 ms while a keyframe was in flight (everything queues behind the burst), widening the stale window exactly then. Late joiner (the plan's check): first whole keyframe 23 ms after "connected" (Mac), 69 ms (P4), instead of ~9 s.
- **A test that lied**: loss "every 200th packet" with a GOP of ~196 packets (80-packet keyframe + 29 P-frames) hit every keyframe in a row; nothing ever decoded and it looked like a Chrome bug (x264's small keyframes slipped through). Simulated loss is random now (xorshift, fixed seed: the same losses every run). Also fixed in the tests: `run_until` left its timers armed (the next call ran a dead `check`), and a log vector died before the streamer that writes to it (ASan). On the P4 one loop doing both ends' SRTP at 8 Mbit/s fell behind, sped up and overflowed lwIP's 6-datagram socket queue: no keyframe arrived whole; the tests pace at 3 Mbit/s.
- `peer --gop N --drop N --no-pli`; board `idf.py -DWR_PEER_ARGS="--gop 300 --drop 200" build` (back: `-DWR_PEER_ARGS=`). `call.html`: Chrome's PLI/FIR/NACK counts and total frozen time.
- 387 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88. `tests/test_keyframes.cpp`: FIR byte for byte; PLI/FIR to requests, repeated FIR numbers and other SSRCs ignored; the answer to Chrome's real offer keeps exactly `nack pli` and `ccm fir`; the three rules with timings; give-up; loss → PLI → keyframe → recovery through ICE/DTLS/SRTP (recoveries 36–680 ms); the late joiner.

### Step 34 — NACK: resending what was lost
- **Two ways to repair loss**: a new keyframe (PLI, Step 33: a whole picture, after Chrome's ~3 s wait, a freeze) or the one missing packet again (**NACK**, RFC 4585 §6.2.1, RTPFB FMT 1: a lost sequence number + a 16-bit mask for the next 16), about one RTT after the loss. NACK is the first line; PLI the fallback when a resend cannot help (too old, too much loss). We list `a=rtcp-fb:<pt> nack` now (with `nack pli`, `ccm fir`).
- **`rtp::PacketHistory`** (sender): every packet as it LEFT, already SRTP-encrypted: a resend is the same bytes, no crypto (~0.5 ms saved per packet on the P4), same SRTP index (the receiver never saw it; a late original would be dropped by its replay check). Bounded by age (1 s) and bytes (1 MB); consecutive sequence numbers, so a lookup is one 16-bit subtraction. Rules: not in the history → nothing (the receiver falls back to PLI); resent less than one RTT ago → ignored (asked before our resend could arrive); resends limited to half the pacing rate (a token bucket: loss often means congestion). `PeerConnection::protect_rtp` + `send_srtp_packet` split `send_rtp`, so a packet is encrypted once, kept, and sent again unchanged. The **pacer** puts resends ahead of waiting media, in order among themselves: a frame is waiting for them.
- **`rtp::NackTracker`** (receiver, for the tests now and B2 later): skipped numbers are missing; asked again once per RTT, at most 10 times, for at most 1 s; sending order kept across the 16-bit wrap; a jump of thousands is not loss to repair. (Chrome also waits a moment before the first NACK in case of reordering.)
- **Plain resend vs RTX** (RFC 4588: a stream of its own, own PT/SSRC/sequence numbers, the original number inside): plain needs no SDP. Its cost showed in Chrome's stats: `retransmittedPacketsReceived` stayed 0 though every resend arrived; a plain resend looks like the original, so the receiver cannot tell late from repaired (loss statistics, bandwidth estimation: RTX for B1).
- **Measured**, 20 s, 1 loss in 200 packets, a keyframe every 10 s:

  | | frames decoded | frozen | PLI | Chrome "lost" |
  |---|---|---|---|---|
  | Mac, resending on | 564–597 | 0.2 s | 0 | 0 |
  | Mac, `--no-nack` | 180–182 | 12.8 s | 5 | 16 |
  | P4 over 5 GHz Wi-Fi, resending on | 268 (all, 15 fps) | 0 s | 0 | 0 |
  | P4, `--no-nack` | 43 | 9.4 s | 6 | 14 |

  Every NACK answered (P4: 11 of 11, RTT ~20 ms); no keyframe needed at all. History peak 137–202 packets, 150–220 kB. Chrome's jitter buffer 21–37 ms with resends, 35–54 ms without: waiting one RTT for a packet is cheaper than a keyframe burst. Limits: a long RTT (resends too late: FEC), a lost LAST packet (no later packet shows the gap), a link too slow (only a lower bitrate helps: B1).
- `peer --no-nack` (not listed, no history, nothing resent); a NACK line every second; `call.html`: resent packets and jitter buffer delay.
- 394 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88. `tests/test_nack.cpp`: history across the wrap, the same bytes back, age and byte limits, the RTT and budget rules; tracker gaps, retries, giving up, wrap order; resends ahead of media in the pacer; through ICE/DTLS/SRTP with one packet in 40 lost and keyframe requests OFF: all 120 frames whole and identical, slowest repair 11 ms (Mac) / 13 ms (P4).

### Step 35 — The camera experiment: the P4's hardware encoder and the SC2336, measured
- **`esp32/camera_lab`** (no WebRTC): SC2336 → MIPI-CSI → ISP → YUV420 → `esp_h264` hardware encoder, and the same encoder fed a synthetic picture; analysed ON the board with our Step 27/29 analyzer (it is plain C++), recordings served over HTTP and decoded on the Mac. Espressif's `esp_video` 2.6.0 (which pins `esp_h264` 1.4.*) and `esp_cam_sensor` are the one exception to "Mbed TLS is the only library": hardware drivers, no WebRTC code. All answers are in the "P4 media pipeline facts" table (🔬).
- **What the encoder produces**: Constrained Baseline, **level 4.1** at 1080p (`42c029`; our SDP still says `42e01f`), CAVLC, one reference frame, POC type 2; Annex B with 4-byte start codes, **one slice per frame**, SPS + PPS before every IDR, nothing else. A 1080p keyframe is 70–200 RTP packets. Keyframe : P-frame ≈ 5.6–6.5 on real detail (synthetic, and a lit room), ≈ 1.1 on a dark scene where sensor noise makes every P-frame expensive.
- **Documentation against measurement**: `force_idr()` gives an IDR on the very next frame, but the GOP **restarts** there (documented: unchanged). `set_bitrate()` acts on the next frame, SPS/PPS unchanged, hovers ~1.6× above a lowered target, ~1 s to climb back. An output buffer too small for an IDR **never recovers** (every frame fails and is retried as an IDR). The capture buffer's timestamp and sequence are **0**: we stamp at `DQBUF`.
- **The pixel budget**: ~62 Mpixel/s. 1080p 33.6 ms per frame alone (30 fps, no headroom), 720p 15.3 ms, 640×480 5.7 ms; dual 1080p + 480p 39.2 ms per pair (25.5 fps); CPU ~3 % (hardware). **Camera + encoder: 26.9–27.1 fps, not 30.** The same synthetic picture encodes in 37.5 ms while the camera streams: shared PSRAM bandwidth, not content. Measure the pipeline, not its parts. Step 37: 1080p25 or 720p30.
- **Memory is blocks, not totals**: with 26 MB of PSRAM free the encoder could not be opened and a 6 MB buffer could not be allocated (fragmented; a failed `new` is `abort()` with exceptions off). A second 1080p encoder could not be opened after closing the first. The lab runs the camera first on fresh memory and reuses one encoder; a product allocates camera, encoder and recording buffers at start-up and keeps them. The stack's web server builds a response in memory several times over: the lab sends recordings straight from their buffers.
- **The picture**: correctly exposed in a lit room (the first, dark recordings were a dark scene); a **green tint** (white balance) and quality **pulsing** within a GOP (QP 27–45) are left for Step 37.
- Found on the P4 + C5 core board with the default pins (SCCB SCL 8 / SDA 7), PID 0xcb3a. Build: `idf.py -B build_p4_c5 -DWR_BOARD=esp32p4_c5_core_board build`; report at `http://<P4>/report.txt`.

### Step 36 — The real stream's load on the stack: 1080p from the P4, without the camera
- 🎉 **The P4 streams 1080p at 4 Mbit/s to Chrome at full rate**: a clip of the hardware encoder's own output (Step 35), in a flash partition, looped; 547–561 of ~600 frames in 20 s at 30 fps, nothing lost, no freezes; ~440 packets/s; core 0 ~30 % busy, core 1 idle. Recorded video, so no camera and no encoder ran: every limit found belongs to the stack. (Steps 31–34 ran at ~100 packets/s; both bugs below needed the real load to show.) All on **5 GHz**; 2.4 GHz not measured.
- **SRTP 480 → ~150–240 µs per packet.** `esp32/srtp_bench` timed the variants on the board. The AES hardware was already in use; the time went into the CALLS: each call into the library costs ~23 µs whatever it does, and AES-CM made five per packet (16 blocks each): 236 µs. The library's own counter mode over the whole payload: ~105 µs, the same bytes (SRTP's AES-CM is standard CTR: the IV's last 16 bits are zero). The HMAC's SHA-1 was Step 22's, by hand, in software: 227 µs per packet; the library's on the SHA hardware, from clones of the two prepared key states: ~66 µs. `Aes128Ctr` (crypto/aes.h), `AesCmStream` on top of it, `HmacSha1` with the library's states and ours as the fallback; the hand-built ones stay as the reference (two tests compare them at every length; RFC 3711 vectors, libsrtp's and Chrome's packets unchanged). The optimised build (-O2, now on for the peer) gave only 15 %. In the running app ~240 µs per packet (bench 152–179, cause not found): ~11 % of a core per 4 Mbit/s viewer instead of 20 %.
- **Internal RAM is a budget of its own.** 32 MB of PSRAM, ~370 kB of internal RAM free, and DMA buffers (AES hardware, the Wi-Fi link) can ONLY come from internal RAM. By default allocations under 16 kB go there: at 4 Mbit/s the NACK history alone is ~620 kB of 1.2 kB packets. When it ran out, the failures appeared far from the cause: `esp-aes: Failed to allocate memory`, 37 packets "refused by the socket", 2.9 s of freezes. Fix: allocations ≥ 512 bytes go to PSRAM, 128 kB of internal RAM reserved (`sdkconfig.defaults`); the board's report shows internal RAM free and its lowest ever.
- **One failure hid another**: the packet that could not be encrypted was never stored, the history took the gap for a new stream and started afresh, and Chrome's 34 NACKs found nothing. `PacketHistory` now fills a small gap with empty entries ("not here").
- **The SDP says what the stream is**: `profile-level-id` from the stream's own SPS (`42c029`, level 4.1, not the fixed `42e01f`); the profile decides the match, the level tells the decoder how much to expect. Chrome accepts it both ways.
- **Pacing scales with the bitrate** (P4, 5 GHz, 4 Mbit/s stream): at 6 Mbit/s a keyframe waits ~295 ms and Chrome's jitter buffer grows to ~140 ms; at 10: 160–200 ms, 85–170 ms, an occasional short freeze; at **20: 35–44 ms, 27–30 ms**. With 1 packet in 200 lost on purpose: 47–49 NACKs, all resent, 0 lost, 0 freezes, 0 PLI.
- `peer --video flash` + `esp32/peer/make_clip.py` (header: magic, length, CRC-32) + a 6 MB `clip` partition, memory-mapped (FileSource still copies it into PSRAM once); CPU and internal-RAM line per second on the board. At -O2 the compiler wanted a bound on the TLS PRF's seed length (added). The camera lab's download server got receive/send timeouts (a browser's idle spare connection had stalled it).
- 398 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88.

### Step 36 follow-up — as much as possible in PSRAM
- **`esp32/psram.defaults`**, for every ESP app: heap allocations try PSRAM first (threshold 0; 128 kB of internal RAM kept back for code that asks for internal or DMA memory), lwIP's buffers, esp-hosted's transport buffers and task stacks (the biggest single gain, ~170 kB). Task stacks are chosen in code: `platform::start_thread` and the peer's loop task put theirs in PSRAM. Peer, 1080p call: internal RAM free at start **371 → 551 kB**, lowest during a call **219 → 397 kB**; CPU, SRTP time and loss unchanged.
- **The rule that comes with PSRAM stacks**: such a task must never write or MAP flash; the flash driver switches the cache off (PSRAM with it) and asserts. Found at once: mapping the clip partition from the new PSRAM stack asserted. Flash work (Wi-Fi start-up's NVS, mapping the clip) happens in `app_main` on its internal stack, before the PSRAM tasks start.
- **Bisected, not guessed**: with everything moved, the board crashed now and then at start-up inside the IDF ("Store access fault" while the main task is created). Adding the settings back one at a time, 16–40 reset-and-call cycles each, found it: Mbed TLS's allocations in PSRAM (3 of 24 cycles; 0 of 128 without). Left out. The first guess (libraries' `.bss`) was wrong; it stays out only because it was never tested alone.
- A cost: the unit test's SRTP round trip, whose buffers moved from internal RAM to PSRAM, fell 2013 → 1290 packets/s. The app's packet buffers were in PSRAM since Step 36 already. Hot per-packet buffers are faster in internal RAM: a candidate if SRTP becomes the limit.

### Step 37 — The P4's camera live in Chrome
- 🎉 **The SC2336 camera, live in Chrome from the P4, 1920×1080 at 25 fps**: 0 lost, 0 freezes, Chrome's jitter buffer 40–47 ms; ~2.9 Mbit/s at QP 28; encode 35–36 ms of the 40 ms frame budget; CPU core 0 ~40 %, core 1 ~10 %; internal RAM 358 kB free. 720p30 works too (30 fps, encode 15 ms of 33, 0 freezes). Both directions of negotiation, on 5 GHz and on 2.4 GHz alike. 1080p30 is out (Step 35: ~27 fps with the camera running).
- **`media::CameraSource`** (`src/media`): the camera as a frame-bus source behind a small `Camera` interface, so the logic — a thread, start/stop by the bus, keyframe requests, dropping when the loop is behind — runs on the Mac with a fake camera (3 tests) and on the board with the real one. Capture and encode on ONE thread (the encoder is hardware; the CPU waits). When the loop falls behind, a PICTURE is handed back unencoded, never an encoded frame dropped (the stream stays decodable).
- **`esp32/components/wr_camera`**: the SC2336 + esp_h264. Step 35's lessons built in: everything big allocated when the camera opens (start/stop only switch streaming); frames stamped at dequeue (the driver's stamp is 0); the sensor mode switched at run time (`VIDIOC_ENUM_SENSOR_FMT` / `VIDIOC_S_SENSOR_FMT`, by name); the SDP's `profile-level-id` learned from one frame encoded at open (`42c029` at 1080p, `42c01f` at 720p); keyframe and bitrate requests only set flags, the capture thread applies them, so ONE thread touches the encoder. `peer --video camera [--camera 1080p25|720p30] [--bitrate] [--qp MIN-MAX]`; per-second report: encode time, QP range per second, the picture's average colour.
- **Pacing at 5× the bitrate, not 2.5×** (libwebrtc's factor): at 2.5× a 1080p keyframe waited up to ~0.6–1 s in the pacer and Chrome froze 1–5 times in 20 s; at 5× (20 Mbit/s for 4) the longest wait is 2 ms. Same on the 2.4 GHz network (0 lost, 0 refused; 10 Mbit/s also clean there).
- **The quality pulsing explained**: per-frame QP (read from each frame's slice header, with the SPS/PPS kept from the last IDR — the first version parsed frames alone and so saw only IDRs) shows esp_h264's rate control swinging over the WHOLE allowed range every second (10–45 → 20–45; 20–40 → 20–40, IDRs stuck at 40). A narrow range makes it near constant quality: **28–34** stayed at 28, sharp, 2.75 Mbit/s for a 4 Mbit/s target; the bitrate then follows the scene (measured on a mostly still scene only).
- **Measured, not assumed**: a PLI's keyframe arrives 89–172 ms later, not within one frame (the request acts on the next frame STARTED, captured up to a frame earlier, plus 36 ms of encoding). SRTP ~345 µs per packet with the camera running against 240 µs without: the ISP's memory traffic shares the PSRAM. The camera stack takes ~170 kB of internal RAM. The green tint of Step 35's recordings did not reappear: average colour U ≈ 120, V ≈ 132 (128 = neutral), a slightly warm cast, and the right tuning file (eco5) for this chip; cause not found.
- **A stale build setting**: `WR_PEER_PACE=5`, left in the board's CMake cache since Step 31, silently overrode the pacing (a 4–4.8 Mbit/s stream paced at 5: the queue grew to 1.7 s). Cleared; when numbers disagree with the configuration, check what the build received.
- `call.html`: Chrome's average QP; `?clock=1` shows a millisecond clock for a glass-to-glass photo (latency not yet measured).
- 401 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88.

### Step 38 — Several viewers at once: a table of sessions
- 🎉 **One camera, three viewers.** On the Mac, three Chromes against `peer`: 30 fps each, 0 lost, 0 freezes; a fourth page is told "the camera is busy" (Bye `out-of-resources`). On the **P4** (1080p25, 2.4 GHz): three viewers at ~2.4 Mbit/s each (`--bitrate 1.5`; the QP 34 ceiling keeps it above the target): 22–33 fps, 0–2 lost, ~5 short freezes per viewer (1.3–2.2 s in 40 s), at the moments Wi-Fi refused sends. At 4 Mbit/s each (12 Mbit/s) the link and core 0 (94 %) give up: 11–14 s frozen per viewer.
- **Every message names its session** (`pc::SessionId`). The SIGNALING part chooses the ids, one per CALL ATTEMPT: a viewer that starts over gets a new one, so a late message for the old attempt finds nothing instead of ending the new call. The harness stamps them; a page never names one, so it cannot reach another page's session. Not Matter's `WebRTCSessionID` (allocated per node, sometimes only after our offer): the adapter (Step 39) keeps a table. Wire format **v2**: a u16 session after the type; Bye carries a reason (hangup, out-of-resources, replaced, failed, setup-timeout); a reason this build does not know reads as unknown, the bye still counts.
- **The camera ends sessions too, and says why**: table full → `out-of-resources` (nothing created); DTLS refused, or consent lost on a path it had → `failed`; the viewer's close_notify → `hangup`; not connected 30 s after it began → `setup-timeout`; a bad offer or answer → `failed`. Before, a vanished viewer held its slot until something else ended it. ICE that never had a path is not ended at once: a late candidate revives the checks, so it waits for the deadline.
- **Removing an object from inside its own callback.** A Bye can arrive while the session's PeerConnection is on the stack (we send a candidate → the WebSocket send fails → the harness reports the page gone → Bye). Each session counts how deep we are in it (a guard in every callback and in handle); removal marks it removed FIRST (it sends and hears nothing more), takes it out of the table, stops its video at once (the frame bus allows that), destroys it at once when not busy, else moves it to a graveyard emptied by a 0 ms timer; the Bye goes out LAST (whoever receives it may call straight back). The harness looks the viewer up again after anything that can run other code.
- **A restarted partner, told apart from a bounced link**: Ready / Hello carry a random number per program run (epoch). The same: only the link bounced. A new one: the other program forgot everything — a restarted streamer's viewers get bye `failed`; a restarted signaling part's sessions are ended in the streamer at once, not after 30 s of consent. Measured with the split programs: the streamer killed and restarted mid-call, both pages showed "the camera ended the call: failed". Held messages are per session now (8 sessions × 16 messages): one viewer starting over never drops another's held offer.
- **What a viewer costs on the P4** (core 0, 1.5 Mbit/s setting): 1 viewer ~25 %, 2 ~43 %, 3 ~70 % (peaks 99 %); core 1 ~10 %. The camera and the encoder are shared; packetizing, pacing, SRTP (~310 µs per packet) and every Wi-Fi send are per viewer: ~20 % of core 0 each, SRTP only ~5 % of it (the rest not yet profiled). The limits are Wi-Fi airtime and core 0, not the encoder: 3 sessions by default (`--max-viewers`). The road to more: core 1, the send path, a 480p stream for extra viewers, an SFU out of the home.
- **Overload shows a Step 31 weakness**: a packet waiting longer than `max_queue_ms` makes the pacer empty its whole queue (867 packets in 5 ms after a 2.4 s wait), which makes the congestion worse. Left for congestion control.
- Sockets: `esp32/lwip.defaults` raises lwIP's 10 to 16 (with 3 viewers ~12 at peaks, counted); the peer app refuses to build with fewer. Existing sdkconfigs keep the old value until changed by hand.
- `#<session>` on every program line; `peer --max-viewers N`; the per-second report has one block per session; `call.html` shows its session and why the camera ended a call; the harness takes up to 8 pages.
- **Glass to glass** (Step 37's camera, 1080p25, 2.4 GHz, three photos of the `?clock=1` page beside its own picture): **≈180 ms** (175–192 ms).
- 411 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88. `tests/test_sessions.cpp`: three viewers each get exactly the frames the source published, three SSRCs, the fourth refused, a PLI counted by its own session only, one bye leaves the others running, the freed slot reused, the source stops with the last; a vanished viewer reaped (`failed`), close_notify → `hangup`, the setup deadline; a Bye from inside the session's own callback; messages for unknown sessions never answered; both restarts in the bridge; the harness with real WebSocket pages (ids per page and per attempt, `replaced`, a late message, a refused page, a vanished page).

### Step 38b — Performance with several viewers: measure, then fix what blocks the loop
- 🎉 **Three viewers on the P4 without a freeze**: 1080p25 at ~2.4 Mbit/s each over 2.4 GHz, viewers joining 12 s apart, 40 s each: freezes per viewer 3 / 2 / 1 (1.3 / 1.0 / 0.2 s) → **0 / 0 / 0**; pictures dropped because the loop was behind 61 → **0**; longest wait of a packet in a pacer 764 → **131 ms**; Chrome's jitter buffer 75–105 → **44–59 ms**; core 0 57 → **46 %** (our loop 42 → 34 %).
- **Measured before changing anything.** The board's CPU line now names the tasks (above 2 % of a core, and their core): with 3 viewers our loop ~42 %, lwIP and the link to the Wi-Fi chip ~6 % each, all on core 0 (lwIP and esp-hosted are not pinned, and run there); core 1 only the camera, ~7 % busy. Per packet: SRTP ~300 µs (AES ~250, HMAC ~100, timed separately), handing it to the socket ~200–260 µs: ~10 % of core 0 per viewer, not the "~5 %" assumed in Step 38. And a log line for anything that holds the loop ≥ 10 ms: every join held it ~350 ms in pieces, and the freezes per viewer matched the number of joins it lived through.
- **The console was the biggest piece.** The board's console was UART0 at 115200 baud, besides the USB-Serial-JTAG port we read; every `printf` waited for the UART, which nobody read. One join printed 7.2 kB (SDPs, candidates, DTLS) ≈ 625 ms. Now the console is the USB port only, through the driver with a 16 kB buffer: a `printf` copies and returns. (Without the driver the USB console still waited ~1 ms per 64 bytes.) The lesson: logging is I/O; on a microcontroller it can be the slowest thing in the program.
- **The curve was the second.** The DTLS handshake steps, timed one state at a time, took what the bench predicts for signing and verifying (15–25 ms), but 51–89 ms for the key exchange: we listed X25519 first, Chrome chose it, and the P4 has hardware only for P-256. P-256 first: those steps 89 / 64 / 51 → 15 / 24 / 10 ms; the worst handshake datagram 138 → 65 ms. On the P4 (`esp32/srtp_bench`): P-256 sign 12.6 ms, verify 18.1 ms, ECDH 7.6 ms. Signing cannot use the P4's ECDSA peripheral (it signs only with a key in eFuse; our certificate's key is made at start-up).
- **Smaller**: lwIP core locking (shared, `esp32/lwip.defaults`): sendto runs lwIP in our task instead of passing each packet to the tcpip task, 258 → 208 µs per packet. STUN server names resolved once per device (answers kept 10 min, failures 30 s): a DNS lookup blocks the loop, and lwIP keeps answers but not failures, so an unreachable DNS server would block every join for its whole timeout.
- **Tried and dropped, with numbers**: small buffers in internal RAM instead of PSRAM (SRTP −60–90 µs, send −40 µs, but internal RAM fell to 38 kB free); only the network buffers there (send −30 µs for ~85 kB of internal RAM); AES by polling instead of an interrupt (no change); software AES (the IDF's Mbed TLS refuses its own counter mode, error −135: parked); slower pacing per session (the same freezes; no send was refused by the socket in either run).
- **Left**: one handshake still holds the loop ~65 ms (one signature, one verification), and SRTP + send cost ~10 % of core 0 per viewer while core 1 idles: a media thread on core 1 is the next big step.
- 411 tests (Mac with `-Werror`, ASan + UBSan, TSan; P4); recorder-only 88. The three-viewer session test runs at real time now and says WHY a comparison fails (incomplete frame, gap, different content); on the P4 it failed in 2 of 4 runs before that, then passed twice: watched.

### Step 39 — The Matter adapter: CoreRTC inside esp-matter's camera
- 🎉 **A Matter camera with our stack.** esp-matter's camera example (`esp32/matter_camera`, copied verbatim; only its KVS part replaced by `main/webrtc/webrtc-corertc.cpp`), on the P4 + C5 board: commissioned over Bluetooth (esp-hosted VHCI), controlled by the OHF matter-server, live 1080p25 in its dashboard and on a phone.
- **Matter carries the signaling**: WebRTC Transport Provider (`0x0553`: `ProvideOffer`, `ProvideAnswer`, `ProvideICECandidates`, `EndSession`) on the camera, the Requestor cluster on the controller; Camera AV Stream Management (`0x0551`) allocates the streams first (Step 41). The `0xcf` the dashboard gets is its `AudioStreamAllocate`, refused: no audio yet. The adapter turns commands into `pc::Message`s; Matter's thread posts to our loop, answers go back with `PlatformMgr().ScheduleWork`.
- **Spec details that bit**: every ICE candidate needs `SDPMid` / `SDPMLineIndex`; an SDP is bigger than a UDP packet, so Matter sends it over TCP — and connectedhomeip's single-part PSA AEAD broke exactly those messages (PR #74685, applied locally in esp-matter).
- **Browsers hide their address** behind `xxxx.local` (mDNS candidates). Chrome answers only queries sent from port 5353 to 224.0.0.251, not legacy unicast ones: `ice::mdns::Resolver` shares 5353 (`SO_REUSEPORT`) and joins the group; if the name stays unresolved, the browser's own check gives a peer-reflexive candidate.
- **The C5 is part of the path**: Bluetooth commissioning needed the C5's PSRAM (HCI 0x07, memory); the P4 sends its own Wi-Fi init config to the C5 (`CONFIG_WIFI_RMT_*` decides); 32 static TX buffers left the BLE controller without internal RAM (`r_ble_controller_init` 257) and Matter's BLE shutdown then crashed the P4 at every boot. The P4's reset line does not reset the C5 on this board: power-cycle after a P4 flash.
- **Board fixes**: PSRAM for `malloc` (`std::bad_alloc` aborts with exceptions off); Wi-Fi power save off (Matter starts with modem sleep); esp-hosted TX queue 64; A-MPDU window 6 → 16 (one viewer: 76–154 drops per 5 s → 0).

### Step 39b — Live stays live: one budget, back-off, bitrate, a delay cap
- 🎉 **Three viewers at 1080p25, 4 Mbit/s each, steady**: ~1180 packets/s to the C5, 0 % loss, RTT 15–19 ms; our part of the delay at most 500 ms.
- **One encoder = keyframes at the same moment for every viewer**: N pacers poured N bursts into the link. `rtp::PacerGroup`: one leaky bucket, the viewers' queues take turns (10, 12, 18 Mbit/s for 1–3 viewers).
- **ENOBUFS is a full queue to the C5, not a lost packet**: the pacer backs off (`Outcome::busy`) instead of dropping. An SRTP sender never protects one index twice, so the refused packet waits in its encrypted form and the retry sends exactly those bytes.
- **Late video is worse than lost video**: without a bound the back-off turned overload into ~2 s of delay. Packets older than 500 ms are dropped (`max_delay_ms`), on a busy link after 250 ms.
- **Bitrate adaptation** (`rtp::BitrateController`, the GCC pattern): the link refuses or packets age past 500 ms → ×0.85; worst viewer loss > 10 % → ×(1 − loss/2); clean → +5 %/s after a 2 s hold. Wrong twice first: counting our own keyframe queue as overload, and letting the pacing rate follow the bitrate (4 → 1 Mbit/s in 9 s). Floor 2 Mbit/s: at 1 Mbit/s 1080p loses its colour first (washed, greenish).
- **A busy loop runs timers late**: each 5 ms round got 5 ms of budget though it came every 8–10 ms — the pacer sent at half its rate, cuts said "busy 0". A pacer that is behind is now owed the late time (up to 4 intervals). The loop moved to core 1 (core 0: Wi-Fi, lwIP, ISP, Matter); esp-hosted's unpinned tasks follow the core that wakes them (core 1 now 74–94 %).
- **Scene and light matter**: a dim room barely fills a CBR encoder; bright detail made the 4 Mbit/s real (and the colour cast was the camera's white balance, not the stream).
- Parked: a TCP endpoint ref-count race in connectedhomeip (lwIP thread vs Matter thread), the BLE shutdown crash after a failed controller start. 428 tests on the Mac; the P4 unit-test run is still to do.

### Step 40 — 🎉 Your stack, a Matter camera, in the home
- **Reached in Step 39**: commissioned over Bluetooth, live view through Matter (OHF matter-server dashboard, a phone), host candidates only, three viewers. No separate viewer program: `matterjs-camera-viewer` in the plan does not exist.
- **5 GHz too.** The camera was moved to the 5 GHz network through Matter, no reset: `ArmFailSafe` → `RemoveNetwork` → `AddOrUpdateWiFiNetwork` → `ConnectNetwork` → `CommissioningComplete` (the fail-safe would have reverted it on any failure; `MaxNetworks` is 1 on this camera). Three viewers on channel 149 (802.11ac, −36 dBm): 4.00 Mbit/s each with no bitrate cut at all (2.4 GHz: one cut when the third joined), ~1200 packets/s to the C5, 0 % loss, RTT 13–18 ms, core 1 72–88 % (2.4 GHz: 74–94 %).
- Seen once, idle: the SDIO link to the C5 timed out (0x107), esp-hosted restarted the P4, the board came back on its own (still on 5 GHz).
