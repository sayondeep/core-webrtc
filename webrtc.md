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
| Matter refs | `~/esp/esp-matter/examples/camera`, cluster XMLs in connectedhomeip (`webrtc-provider-cluster.xml`, `webrtc-requestor-cluster.xml`, `camera-av-stream-management-cluster.xml`) |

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

## Phase 1 — STUN  *(the camera's first question: "what is my address?")*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **1** ✅ | UDP echo client/server, `poll()` event loop | `man poll` | Ping/pong with RTT |
| **2** ✅ | Raw STUN Binding Request, hex-dump reply | RFC 8489 §5–6 | Reply bytes visible |
| **3** ✅ | Parse reply → public IP (XOR-MAPPED-ADDRESS) | RFC 8489 §14.2 | Public address printed |
| **4** ✅ | Own STUN server | RFC 8489 §6.3 | Probe ↔ own server |
| **5** ✅ | Chrome uses own STUN server | — | `srflx` from own server in webrtc-internals |
| **6** | FINGERPRINT (`crc32`) | RFC 8489 §14.7 | Wireshark: fingerprint correct |
| **7** | MESSAGE-INTEGRITY (`sha1`, `hmac_sha1`) | RFC 8489 §14.5, RFC 5769 | RFC 5769 vectors pass |
| **8** | **Portability pass**: remove exceptions, add `platform/` (socket, time, random) | ESP-IDF C++ support docs | Builds with `-fno-exceptions -fno-rtti` |
| **9** | 🎯 **ESP32**: `stun_probe` as an ESP-IDF app over Wi-Fi | ESP-IDF Wi-Fi station example | ESP32 prints its public IP |

## Phase 2 — Signaling, Matter-shaped  *(desktop test harness only)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **10** | TCP socket + minimal HTTP server | RFC 9112 (skim) | Browser loads page from your server |
| **11** | WebSocket (handshake via SHA-1 + base64, framing, masking) | RFC 6455 §4–5 | Browser `ws.send()` echoes |
| **12** | `Signaling` interface mirroring Matter: `SolicitOffer`, `ProvideOffer`/`Offer`, `ProvideAnswer`/`Answer`, `ProvideICECandidates`/`ICECandidates`, `EndSession`/`End` — carried as JSON over WebSocket | `webrtc-provider-cluster.xml`, `webrtc-requestor-cluster.xml` | Two browser tabs call each other through your server |

## Phase 3 — ICE, the full agent  *(camera and phone are both behind NAT)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **13** | SDP parser | RFC 8866 §5 | Chrome's offer → structs |
| **14** | SDP generator: offer **and** answer, BUNDLE, rtcp-mux, transceivers/directions, `a=setup:actpass/active/passive` | RFC 8829 §5.2–5.3, RFC 8843, RFC 8842 | Chrome accepts your SDP |
| **15** | Candidate gathering: host + srflx (your STUN client), trickled via signaling | RFC 8445 §5.1, RFC 8838 | Chrome receives your candidates one by one |
| **16** | Connectivity checks: USERNAME, PRIORITY, ICE-CONTROLLING/CONTROLLED, role conflict, check pacing | RFC 8445 §6–7 | Checks succeed both ways |
| **17** | Nomination + consent freshness | RFC 8445 §8, RFC 7675 | 🎉 webrtc-internals: **ICE connected** |
| **18** | mDNS candidates: resolve Chrome's `xxxx.local` names (multicast DNS by hand) | RFC 6762, draft-ietf-mmusic-mdns-ice-candidates | Connects using only `.local` host candidates |

## Phase 4 — Security

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **19** | Demux STUN / DTLS / RTP / RTCP on one port | RFC 7983 §7 | Packets routed correctly |
| **20** | Self-signed **ECDSA P-256** cert + SHA-256 fingerprint in SDP (mbedTLS) | RFC 8122 §5 | Fingerprint matches cert |
| **21** | DTLS client **and** server over your socket (mbedTLS): handshake flights, retransmission, cookie, fingerprint check | RFC 6347, RFC 8842 | 🎉 **DTLS connected** |
| **22** | DTLS-SRTP: `use_srtp` extension, key export → master keys + salts | RFC 5764 §4 | Keys match on both sides |
| **23** | **SRTP/SRTCP by hand**: key derivation, AES-128-CM keystream, HMAC-SHA1-80 auth tag, ROC, replay protection (AEAD-GCM after) | RFC 3711 §3–4, App. B; RFC 7714 | RFC test vectors pass |

## Phase 5 — Video send, H.264  *(the camera's main job)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **24** | H.264 Annex-B reader: NAL units, SPS/PPS/IDR (`ffmpeg`-made `.h264`) | H.264 Annex B, RFC 6184 §1.3 | NAL types listed |
| **25** | RTP packetizer: single NAL, **FU-A**, **STAP-A**; `profile-level-id`, `packetization-mode=1` | RFC 6184 §5–6, RFC 3550 §5 | Wireshark decodes H.264 |
| **26** | 90 kHz timestamps, marker bit, **pacing** | RFC 3550 §5.1 | 🎉 **Chrome plays video from your peer** |
| **27** | RTP header extensions: `mid`, `abs-send-time`, `transport-wide-cc` | RFC 8285, RFC 8843 §15 | Extensions negotiated + seen in Wireshark |
| **28** | RTCP: SR, RR, SDES, compound packets; RTT from SR/RR | RFC 3550 §6 | RTT shown |
| **29** | PLI/FIR → resend IDR (encoder hook) | RFC 4585 §6.3, RFC 5104 | Late joiner gets picture fast |
| **30** | NACK → retransmission buffer, **RTX** stream (separate SSRC) | RFC 4585 §6.2, RFC 4588 | Clean video under 5 % loss |
| **31** | **FEC**: ULPFEC (+ RED), then FlexFEC | RFC 5109, RFC 2198, RFC 8627 | Recovers loss without retransmit |
| **32** | Bandwidth estimation: send-side from TWCC feedback (+ REMB) → target bitrate | draft-holmer-rmcat-transport-wide-cc, GCC draft | Bitrate tracks throttled link |

## Phase 6 — Video receive  *(the other half of every concept)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **33** | Receive Chrome's camera: SRTP decrypt → RTP → H.264 depacketize → `.h264` file | RFC 6184 | `ffplay` shows your webcam |
| **34** | Video jitter buffer: reordering, frame assembly, keyframe waiting; send NACK/PLI as receiver | RFC 3550 App. A.8 | Smooth under loss/reorder |
| **35** | Receiver feedback: RR stats, TWCC feedback generation, REMB | RFC 3550 §6.4.2, TWCC draft | Chrome adapts its bitrate to you |

## Phase 7 — Audio, both ways

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **36** | Opus send (pre-encoded file), 48 kHz clock; G.711 (PCMU) as the simplest codec | RFC 7587, RFC 3551 | Chrome plays audio |
| **37** | Receive talk-back audio: depacketize, audio jitter buffer, DTX/comfort noise | RFC 7587, RFC 3389 | Browser mic → file on your side |
| **38** | A/V sync: RTP ↔ NTP mapping in SR; audio-level header extension | RFC 3550 §6.4.1, RFC 6464 | Lips match |

## Phase 8 — DataChannel: SCTP over DTLS, by hand

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **39** | SCTP packet: common header, chunks, **CRC-32C** | RFC 9260 §3, App. B | Wireshark decodes your SCTP |
| **40** | Association setup over DTLS: INIT / INIT-ACK / COOKIE-ECHO / COOKIE-ACK (state cookie) | RFC 9260 §5, RFC 8261 | Association established with Chrome |
| **41** | Reliable delivery: DATA, TSN, SACK, retransmission timer, gap reports | RFC 9260 §6 | Messages survive loss |
| **42** | **DCEP**: DATA_CHANNEL_OPEN / ACK, stream ids, PPIDs (string/binary) | RFC 8832, RFC 8831 | 🎉 **Chat with Chrome** |
| **43** | Ordered vs unordered; **partial reliability** (`maxRetransmits`, `maxPacketLifetime`) via FORWARD-TSN | RFC 3758, RFC 8831 §6 | Unreliable channel drops stale messages |
| **44** | Fragmentation/reassembly, large messages, flow control (rwnd, `bufferedAmount`), congestion window | RFC 9260 §6.9, §7 | 10 MB file transfer |
| **45** | Channel close: stream reset | RFC 6525 | `channel.close()` works both ways |

## Phase 9 — TURN  *(viewer on cellular, camera at home)*

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **46** | TURN server: Allocate + long-term auth (`md5`), nonce/realm, Refresh | RFC 8656 §5–7, RFC 8489 §9.2 | Chrome gets `relay` candidates |
| **47** | Permissions, Send/Data indications | RFC 8656 §9–11 | Packets relayed |
| **48** | ChannelBind / ChannelData | RFC 8656 §12 | Two browsers call through YOUR relay |
| **49** | TURN **client** in your ICE agent | RFC 8656 | 🎉 Your peer ↔ Chrome with `iceTransportPolicy:'relay'` |
| **50** | TURN over **TCP/TLS** (firewalls) + ICE-TCP candidates | RFC 8656 §3.1, RFC 6062, RFC 6544 | Works with UDP blocked |

## Phase 10 — Session lifecycle

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **51** | Renegotiation: add/remove tracks, transceivers, direction changes | RFC 8829 §5.2–5.4 | Add audio mid-call |
| **52** | ICE restart (network change), teardown (`EndSession`) | RFC 8445 §9 | Survives Wi-Fi reconnect |
| **53** | Multiple viewers: one encoded stream → N sessions, per-session SRTP | — | 3 viewers at once |
| **54** | Stats (getStats-like): bitrate, loss, jitter, RTT, frames | W3C webrtc-stats | Matches webrtc-internals |

## Phase 11 — Multi-party: SFU, simulcast, VP8

| # | Build | Read | ✅ Done when |
|---|---|---|---|
| **55** | VP8 packetizer/depacketizer (picture id, keyframes) | RFC 7741 | VP8 send + receive work |
| **56** | SFU: N peers, forwarding table, PLI/NACK routing, per-peer re-encryption | RFC 7667 | 3-way call through your SFU |
| **57** | Simulcast receive (`rid`, `mid` ext) + layer switching with seq/ts/picture-id rewriting | RFC 8853, RFC 8852 | Switch quality without glitch |
| **58** | SVC concepts (temporal layers) + per-subscriber BWE → layer choice | RFC 7741 §4.2 (TL0PICIDX) | Throttled viewer drops layer |

## Phase 12 — ESP32-P4

| # | Build | ✅ Done when |
|---|---|---|
| **59** | Stack as an ESP-IDF component; lwIP sockets; mbedTLS HW crypto | Desktop file stream runs from ESP32 |
| **60** | Camera capture + HW H.264 encoder; PLI → force IDR; BWE → bitrate | Live camera in Chrome |
| **61** | Mic/speaker (Opus), PSRAM buffers, FreeRTOS task split, Wi-Fi power save off | Two-way audio, stable latency |

## Phase 13 — Matter

| # | Build | ✅ Done when |
|---|---|---|
| **62** | Implement `Signaling` with esp-matter **WebRTC Transport Provider** cluster | Offer/answer via Matter commands |
| **63** | **Camera AV Stream Management**: stream allocation → encoder config | Controller picks resolution/bitrate |
| **64** | End-to-end with a Matter controller (`matterjs-camera-viewer`) | 🎉 **Your stack, a Matter camera** |
| **65** | Compare with esp-matter camera (KVS) on the same P4: module map, flash/RAM/PSRAM, time-to-first-frame | Numbers + comparison in Log |

---

## Concept coverage — every WebRTC concept, and where you build it

| Area | Concepts | Steps |
|---|---|---|
| Transport | UDP, event loop, single-port demux | 1, 19 |
| NAT traversal | STUN, srflx, TURN (UDP/TCP/TLS), relay, ICE-TCP | 2–7, 46–50 |
| ICE | gathering, priorities, checks, roles, nomination, trickle, consent, restart, mDNS | 15–18, 52 |
| Signaling | offer/answer, SDP, BUNDLE, transceivers, renegotiation, Matter commands | 10–14, 51, 62 |
| Security | DTLS handshake & roles, certificates, fingerprints, DTLS-SRTP, SRTP/SRTCP, GCM | 20–23 |
| Media transport | RTP, RTCP (SR/RR/SDES/compound), header extensions, SSRC, timestamps | 25–28 |
| Reliability | NACK, RTX, PLI/FIR, ULPFEC/RED, FlexFEC | 29–31, 34 |
| Congestion control | pacing, TWCC, REMB, GCC, bitrate adaptation | 26, 32, 35, 58 |
| Codecs & payloads | H.264, VP8, Opus, G.711 | 24–25, 36, 55 |
| Receive pipeline | jitter buffers (video/audio), frame assembly, A/V sync | 33–38 |
| DataChannel | SCTP association, TSN/SACK, partial reliability, DCEP, fragmentation, stream reset | 39–45 |
| Multi-party | SFU, simulcast, SVC, layer switching | 56–58 |
| Embedded + Matter | ESP-IDF port, HW encoder/crypto, Matter camera clusters | 8–9, 59–65 |

## Milestones
- [x] Public IP from own STUN client
- [x] Chrome uses own STUN server
- [ ] ESP32 prints its public IP (Step 9)
- [ ] Two tabs call through Matter-shaped signaling (Step 12)
- [ ] ICE connected: your peer ↔ Chrome (Step 17)
- [ ] DTLS connected (Step 20)
- [ ] Chrome plays H.264 from your peer (Step 25)
- [ ] Chrome's webcam saved by your peer (Step 33)
- [ ] Two-way audio (Step 37)
- [ ] DataChannel chat over your own SCTP (Step 42)
- [ ] Connection through your TURN relay (Step 49)
- [ ] 3-way call through your SFU (Step 56)
- [ ] Live camera from ESP32-P4 (Step 60)
- [ ] Your stack as a Matter camera (Step 64)

## Reading list
- **webrtcforthecurious.com** — the chapter matching each phase
- RFCs listed per step (only the cited sections)
- Matter 1.5 spec: Cameras chapter (WebRTC Transport, Camera AV Stream Management)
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
