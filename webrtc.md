# WebRTC From Scratch — C++, Matter Camera Focus

**Goal:** Learn WebRTC end to end by building every layer from raw sockets, in a way that
runs on **ESP32-P4** and plugs into **Matter's WebRTC camera clusters**.

```
  Matter controller (phone / matterjs-camera-viewer)
        │  Matter commands: SolicitOffer / ProvideOffer / ProvideAnswer /
        │                   ProvideICECandidates / EndSession   (+ Offer/Answer/ICECandidates/End back)
        ▼
  ┌────────────────────── YOUR CAMERA STACK (C++) ──────────────────────┐
  │ signaling iface → SDP → ICE (STUN/TURN client) → DTLS → SRTP → RTP   │
  │                                   H.264 + Opus ← encoder / mic       │
  └──────────────────────────────────────────────────────────────────────┘
        ▲ media (UDP, direct or via TURN relay)
  Viewer (Chrome on desktop for testing, Matter controller later)
```

---

## Ground rules

| Rule | Detail |
|---|---|
| Language | C++17, CMake on desktop; same sources build as an ESP-IDF component later |
| Libraries | **None**, except **mbedTLS** (DTLS + AES) — ships in ESP-IDF with HW crypto |
| ESP32-portable | No exceptions, no RTTI (ESP-IDF defaults); platform layer for sockets / time / random; BSD sockets only (lwIP) |
| Signaling | Behind an interface shaped like the Matter WebRTC Transport commands — WebSocket on desktop, Matter on device |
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

---

## What the Matter spec requires of a camera  *(from `webrtc.adoc`, `Camera.adoc`, `CameraAVStreamManagement.adoc`)*

| Requirement | Spec says | Where in plan |
|---|---|---|
| Full WebRTC | Implement **all IETF required elements of RFC 8825** and its dependent RFCs, at least as a "WebRTC Non-Browser" | All of Track A **and** Track B |
| Roles | Camera = **Provider** server + **Requestor** client (mandatory); the reverse roles optional | 12, 41 |
| Signaling flows | **Normal**: controller `ProvideOffer` → camera answers via `Answer` · **Standby**: `SolicitOffer` → camera sends `Offer` (DeferredOffer, ≤ 30 s) · **Camera-initiated** (camera as Requestor) · trickle ICE both ways · `EndSession`/`End` with **EndReason** | 12, 41 |
| Offer *and* answer | Camera must generate both | 14 |
| Multi-stream | Each Matter audio/video stream = its **own `m=` line with unique SSRC** | 14, 36 |
| RFC 8851 `a=rid` | Every video `m=` line carries `max-width`, `max-height`, `max-fps`, `max-br` | 14, 36 |
| RFC 7728 pause/resume | RTCP PAUSE / RESUME / UNPAUSE / REFUSED per SSRC; `a=inactive` = start paused | 36 |
| ICE servers | `ICEServers` (`stun:`/`stuns:`/`turn:`/`turns:` + TLS root via **CAID**) and `ICETransportPolicy` arrive in the command | 15, 34, B4 |
| In-home vs out-of-home | In-home: no STUN/TURN, host candidates, signaling over CASE · Out-of-home: STUN/TURN | 43 |
| Codecs | Video **H.264 mandatory**; HEVC, VVC, AV1 optional · Audio **Opus mandatory**; AAC-LC optional | 23–29 · B7 |
| Metadata feature (optional) | DataChannel with protocol `urn:csa:matter:av-metadata` | B3 |
| Provisional (in progress) | SFrame end-to-end encryption (RFC 9605), RFC 9626 key-frame marking, `UpdateSession` | C2 |
| Push AV (optional cluster) | CMAF ingest over HTTPS/HTTP-2 with TLS client certs | C1 |

## Structure

- **Track A — Core:** the shortest path to a working **Matter camera on ESP32-P4**, built entirely from scratch.
- **Track B — Required plug-ins, done after Track A:** every remaining WebRTC concept. *Later, never skipped.*
  The plan is not finished until every box in Track B is ticked.

The core exposes interfaces so every Track B module plugs in without rewriting the core,
on desktop and ESP32 alike:

| Interface | Core implementation | Track B plug-ins |
|---|---|---|
| `platform::` (socket, time, random, log) | POSIX (macOS), ESP-IDF / lwIP | — |
| `Signaling` (Matter-shaped commands) | WebSocket harness, Matter Provider cluster | — |
| `MediaSource` / `MediaSink` | `.h264`/`.opus` files, P4 camera + encoder, mic/speaker | — |
| `Packetizer` / `Depacketizer` | H.264, Opus | VP8, HEVC, G.711 |
| Candidate gatherers | host, srflx, relay (UDP) | mDNS, TURN-TCP/TLS, ICE-TCP |
| RTP sender/receiver add-ons | NACK retransmit buffer, PLI, audio jitter buffer | header ext, TWCC/GCC/REMB, RTX, FEC, video receive |
| Session add-ons | N viewers, ICE restart | SCTP DataChannel, renegotiation, stats, SRTP-GCM, SFU |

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

## A3 — Signaling, Matter-shaped  *(desktop test harness)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **10** | TCP socket + minimal HTTP server | RFC 9112 (skim) | Browser loads page from your server |
| **11** | WebSocket (handshake via SHA-1 + base64, framing, masking) | RFC 6455 §4–5 | Browser `ws.send()` echoes |
| **12** | `Signaling` interface mirroring Matter: `SolicitOffer`, `ProvideOffer`/`Offer`, `ProvideAnswer`/`Answer`, `ProvideICECandidates`/`ICECandidates`, `EndSession`/`End`; session IDs, EndReason; all three flows (normal, standby/SolicitOffer, camera-initiated) | spec `webrtc.adoc` §Signaling Flows | Two browser tabs call each other through your server, in both offer directions |

## A4 — ICE, the full agent

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **13** | SDP parser | RFC 8866 §5 | Chrome's offer → structs |
| **14** | SDP generator: offer **and** answer, BUNDLE, rtcp-mux, `a=setup:actpass/active/passive`, one `m=` line per stream, `a=rid` with `max-width/height/fps/br` | RFC 8829 §5.2–5.3, RFC 8843, RFC 8842, RFC 8851 | Chrome accepts your SDP |
| **15** | Candidate gathering: host + srflx (ICE servers + `ICETransportPolicy` from the command), trickled via signaling | RFC 8445 §5.1, RFC 8838 | Chrome receives candidates one by one |
| **16** | Connectivity checks: USERNAME, PRIORITY, ICE-CONTROLLING/CONTROLLED, role conflict, pacing | RFC 8445 §6–7 | Checks succeed both ways |
| **17** | Nomination + consent freshness | RFC 8445 §8, RFC 7675 | 🎉 webrtc-internals: **ICE connected** |

## A5 — Security

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **18** | Demux STUN / DTLS / RTP / RTCP on one port | RFC 7983 §7 | Packets routed correctly |
| **19** | Self-signed **ECDSA P-256** cert + SHA-256 fingerprint (mbedTLS) | RFC 8122 §5 | Fingerprint matches cert |
| **20** | DTLS client **and** server over your socket: flights, retransmission, cookie, fingerprint check | RFC 6347, RFC 8842 | 🎉 **DTLS connected** |
| **21** | DTLS-SRTP: `use_srtp`, key export | RFC 5764 §4 | Keys match on both sides |
| **22** | **SRTP/SRTCP by hand**: KDF, AES-128-CM, HMAC-SHA1-80, ROC, replay protection | RFC 3711 §3–4, App. B | RFC test vectors pass |

## A6 — Camera media

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **23** | H.264 Annex-B reader: NAL units, SPS/PPS/IDR | H.264 Annex B, RFC 6184 §1.3 | NAL types listed |
| **24** | RTP + H.264 packetizer: single NAL, **FU-A**, **STAP-A**; `profile-level-id` | RFC 3550 §5, RFC 6184 §5–6 | Wireshark decodes H.264 |
| **25** | 90 kHz timestamps, marker bit, **pacing** | RFC 3550 §5.1 | 🎉 **Chrome plays video from your peer** |
| **26** | RTCP: SR, RR, SDES, compound; RTT | RFC 3550 §6 | RTT shown |
| **27** | PLI/FIR → IDR (encoder hook) | RFC 4585 §6.3, RFC 5104 | Late joiner gets picture fast |
| **28** | NACK → retransmission buffer | RFC 4585 §6.2 | Clean video under loss |
| **29** | Opus send, 48 kHz clock | RFC 7587 | Chrome plays audio |
| **30** | Talk-back: receive Opus, audio jitter buffer | RFC 7587, RFC 3550 App. A.8 | Browser mic → file |
| **31** | A/V sync: RTP ↔ NTP in SR | RFC 3550 §6.4.1 | Lips match |

## A7 — TURN  *(viewer on cellular, camera at home)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **32** | TURN server: Allocate + long-term auth (`md5`), Refresh | RFC 8656 §5–7, RFC 8489 §9.2 | Chrome gets `relay` candidates |
| **33** | Permissions, Send/Data, ChannelBind/ChannelData | RFC 8656 §9–12 | Two browsers call through YOUR relay |
| **34** | TURN **client** in your ICE agent | RFC 8656 | 🎉 Your peer ↔ Chrome, relay only |

## A8 — Camera sessions

| # | Build | ✅ Done when |
|---|---|---|
| **35** | Multiple viewers: one encoded stream → N sessions, per-session SRTP | 3 viewers at once |
| **36** | Multi-stream: several video/audio streams per session (own `m=`/SSRC, `a=rid`), **RFC 7728 pause/resume**, `a=inactive` start | Viewer pauses/resumes a stream without renegotiation |
| **37** | ICE restart (network change), teardown (`EndSession`/`End` + EndReason) | Survives Wi-Fi reconnect |

## A9 — ESP32-P4

| # | Build | ✅ Done when |
|---|---|---|
| **38** | Stack as an ESP-IDF component; lwIP; mbedTLS HW crypto | File stream from ESP32 plays in Chrome |
| **39** | Camera capture + HW H.264 encoder; PLI → force IDR | Live camera in Chrome |
| **40** | Mic/speaker (Opus), PSRAM buffers, FreeRTOS task split, Wi-Fi power save off | Two-way audio, stable latency |

## A10 — Matter

| # | Build | ✅ Done when |
|---|---|---|
| **41** | `Signaling` over esp-matter **WebRTC Transport Provider** server + **Requestor** client: all three flows, CurrentSessions, EndReason | Offer/answer via Matter commands |
| **42** | **Camera AV Stream Management**: stream allocation → encoder config, stream IDs ↔ `m=` lines | Controller picks resolution/bitrate |
| **43** | End-to-end with `matterjs-camera-viewer`: **in-home** (host candidates, no STUN/TURN), then **out-of-home** (ICEServers from the command) | 🎉 **Your stack, a Matter camera** |
| **44** | Compare with esp-matter camera (KVS) on the same P4: module map, flash/RAM/PSRAM, time-to-first-frame | Numbers in Log |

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
| **B6 Multi-party** | VP8 · SFU (forwarding, PLI/NACK routing, per-peer SRTP) · simulcast (`rid`) + layer switching · SVC temporal layers | RFC 7741, RFC 7667, RFC 8853, RFC 8852 | 3-way call through your SFU |
| **B7 More codecs + Matter split mode** | G.711 · HEVC · AV1 · VVC · AAC-LC · signaling on C6, streaming on P4 | RFC 3551, RFC 7798, AOM AV1 RTP payload spec, RFC 9328 (VVC), esp-matter `split_mode` | Split-mode camera works; optional Matter codecs stream |

---

# Track C — Future (after A and B)

| Module | What | Read | ✅ Done when |
|---|---|---|---|
| **C1 Push AV Stream Transport** | HTTP/2 client by hand (frames, HPACK) over TLS with client certificates (mbedTLS) · ISOBMFF/**CMAF** muxer (fMP4: `ftyp`/`moov`/`moof`/`mdat`) for H.264 + Opus + metadata · DASH-IF ingest Interface-1 (CMAF) and Interface-2 (DASH/HLS) · segment numbering · triggers (continuous, motion zones, command) | spec `PushAVStreamTransport.adoc`, RFC 9113, RFC 7541, DASH-IF Live Media Ingest 1.2, ISO/IEC 23000-19 | Camera uploads triggered clips to your ingest server |
| **C2 SFrame E2EE** *(provisional in spec)* | SFrame per-frame encryption, AES-256-CTR suites, KID ratcheting, RTP SFrame packetization, RFC 9626 key-frame marking, `UpdateSession` | RFC 9605, RFC 9626, draft-ietf-avtcore-rtp-sframe | Encrypted frames decrypt end to end |

---

## Concept coverage — every WebRTC concept, and where you build it

| Area | Concepts | Where |
|---|---|---|
| Transport | UDP, event loop, single-port demux | 1, 18 |
| NAT traversal | STUN, srflx, TURN (UDP), relay · TURN TCP/TLS, ICE-TCP | 2–7, 32–34 · B4 |
| ICE | gathering, priorities, checks, roles, nomination, trickle, consent, restart · mDNS | 15–17, 37 · B4 |
| Signaling | offer/answer, SDP, BUNDLE, `a=rid`, Matter commands + flows · renegotiation | 10–14, 41 · B5 |
| Security | DTLS & roles, certificates, fingerprints, DTLS-SRTP, SRTP/SRTCP, replay · GCM | 19–22 · B5 |
| Media transport | RTP, RTCP (SR/RR/SDES/compound), SSRC, timestamps · header extensions | 24–26 · B1 |
| Reliability | NACK retransmit, PLI/FIR · RTX, FEC | 27–28 · B1 |
| Congestion control | pacing · TWCC, GCC, REMB, bitrate adaptation | 25 · B1, B6 |
| Codecs | H.264, Opus · VP8, G.711, HEVC | 23–24, 29 · B6, B7 |
| Receive pipeline | audio jitter buffer, A/V sync · video jitter buffer, frame assembly, DTX | 30–31 · B2, B5 |
| DataChannel | SCTP, TSN/SACK, partial reliability, DCEP, fragmentation, stream reset | B3 |
| Multi-stream / multi-party | multiple viewers, multi-stream, RFC 7728 pause/resume · SFU, simulcast, SVC | 35–36 · B6 |
| Embedded + Matter | ESP-IDF port, HW encoder/crypto, Matter camera clusters, split mode | 8–9, 38–44 · B7 |
| Recording / upload | HTTP/2, TLS client certs, CMAF/fMP4, DASH-IF ingest | C1 |
| End-to-end encryption | SFrame | C2 |

## Milestones
- [x] Public IP from own STUN client (Step 3)
- [x] Chrome uses own STUN server (Step 5)
- [x] ESP32 prints its public IP (Step 9)
- [ ] Two tabs call through Matter-shaped signaling (Step 12)
- [ ] ICE connected: your peer ↔ Chrome (Step 17)
- [ ] DTLS connected (Step 20)
- [ ] Chrome plays H.264 from your peer (Step 25)
- [ ] Two-way audio (Step 30)
- [ ] Connection through your TURN relay (Step 34)
- [ ] Live camera from ESP32-P4 (Step 39)
- [ ] **Your stack, a Matter camera (Step 43)**
- [ ] B1 Quality · [ ] B2 Video receive · [ ] B3 DataChannel · [ ] B4 Connectivity · [ ] B5 Session · [ ] B6 Multi-party · [ ] B7 Codecs + split mode — **all required**
- [ ] C1 Push AV · [ ] C2 SFrame — future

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
