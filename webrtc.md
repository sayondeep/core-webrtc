# WebRTC From Scratch — C++ Learning Plan

**Goal:** Build a complete WebRTC system in C++ from raw sockets — STUN server, TURN server,
signaling, a media peer, and an SFU — that real Chrome browsers connect to.
Final stretch: run the peer on ESP32.

```
 Browser A ─┐                          ┌─ Browser C
            ├──►  YOUR SFU (C++)  ◄────┤
 Browser B ─┘      ▲          ▲        └─ ESP32 (your stack)
                   │          │
       YOUR signaling     YOUR STUN / TURN
```

---

## Ground rules

| Rule | Detail |
|---|---|
| Language | C++17, CMake, no external libraries |
| Only exception | **mbedTLS** — DTLS handshake + AES primitive (same library ESP32 uses) |
| Tests | Own tiny test macro (no gtest). Every step starts with **failing tests** |
| Other peer | Chrome + one small `web/index.html` |
| Tools (not linked) | Wireshark, `ffmpeg`/`ffplay` CLI, `chrome://webrtc-internals`, `openssl` CLI |
| Reference (read, never link) | libdatachannel, libjuice, libsrtp, Pion sources |

### Who writes what
- **Claude:** writes all the code — heavily commented, with RFC section references inline.
- **You:** read it, run it, watch it on the wire, break it, ask questions.

### Loop for every step
1. Read the code for the step alongside the RFC section it cites.
2. **Predict** what you'll see (bytes / Wireshark / browser) before running.
3. Run it. Verify against the real thing (Wireshark decodes it / browser accepts it).
4. **Break it on purpose** — change one line, predict the failure, confirm.
5. Write 3–5 lines in the *Log* section.

### Build & run
```bash
cmake -B build && cmake --build build -j

./build/udp_echo server 9000  # terminal 1
./build/udp_echo client 127.0.0.1 9000   # terminal 2
```

---

## Project layout

```
webRTC/
  CMakeLists.txt
  src/
    core/     socket.*  loop.*  bytes.*  log.*          (Claude)
    crypto/   sha1.*  hmac.*  md5.*  crc32.*            (you)
              aes.* (mbedTLS wrapper)  dtls.*           (Claude scaffold, you finish)
    stun/     message.*  attrs.*                        (you)
    ice/      ice_lite.*  agent.*                       (you)
    turn/     server.*  allocation.*                    (you)
    signal/   http.*  websocket.*  rooms.*              (Claude http, you websocket)
    sdp/      parse.*  build.*                          (you)
    rtp/      rtp.*  rtcp.*  vp8.*  jitter.*  ivf.*     (you)
    srtp/     srtp.*                                    (you)
    sfu/      router.*  simulcast.*  bwe.*              (you)
    sctp/     (optional, Phase 5)
  apps/       stun_client  stun_server  turn_server  signal_server  peer  sfu
  tests/      test_*.cpp   vectors/ (RFC test vectors, captured packets)
  web/        index.html
  tools/      ffmpeg commands, pcap captures
```

---

## Phase 1 — STUN: "What is my public address?"
*Each step is small, runs on its own, and introduces only what it needs.*

| # | Build | New code | Read | ✅ Done when |
|---|---|---|---|---|
| **1** ✅ | UDP echo client/server | `socket`, `loop` | `man poll`, `man recvfrom` | Ping/pong with RTT |
| **2** ✅ | Send a raw STUN Binding Request to Google, hex-dump the reply | `bytes.h` (big-endian writer) | RFC 8489 §5–6 | Reply bytes visible; Wireshark shows "STUN Binding Success" |
| **3** ✅ | Parse the reply → print your public IP | STUN parser, XOR-MAPPED-ADDRESS | RFC 8489 §14.2 | `Your public address: x.x.x.x:port` |
| **4** ✅ | Your own STUN server; your client talks to it | STUN server | RFC 8489 §6.3 | Your client ↔ your server works |
| **5** | Chrome uses your STUN server | tiny `index.html` | — | `srflx` candidate in Chrome from YOUR server |
| **6** | FINGERPRINT attribute | `crc32` | RFC 8489 §14.7 | Wireshark shows "fingerprint correct" |
| **7** | MESSAGE-INTEGRITY attribute | `sha1`, `hmac_sha1` | RFC 8489 §14.5, RFC 5769 | RFC 5769 test vectors pass |

## Phase 2 — Signaling & TURN

| # | Build | New code | Read | ✅ Done when |
|---|---|---|---|---|
| **8** | HTTP server serving `index.html` | TCP socket, HTTP | RFC 9112 (skim) | Browser loads page from your server |
| **9** | WebSocket echo | WebSocket handshake + framing | RFC 6455 §4–5 | Browser `ws.send()` echoes back |
| **10** | Signaling server with rooms | JSON relay | — | 🎉 Two tabs make a video call via YOUR signaling |
| **11** | TURN Allocate (+ long-term auth) | `md5`, TURN server | RFC 8656 §5–7, RFC 8489 §9.2 | Chrome gets `relay` candidate |
| **12** | TURN Permissions + Send/Data | relay logic | RFC 8656 §9–11 | Packets relayed |
| **13** | TURN ChannelBind/ChannelData | channels | RFC 8656 §12 | 🎉 Two browsers call through YOUR TURN |

**Concepts:** NAT types, host/srflx/relay candidates, why TURN exists, 5-tuples.

---

## Phase 3 — Your own WebRTC peer  (steps will be split small as we get there)
*C++ peer ↔ Chrome. Receive first, then send.*

| # | Build | Read | Done when |
|---|---|---|---|
| 3.1 | **SDP parser** | RFC 8866 §5 | Parses Chrome's offer into structs |
| 3.2 | **SDP answer builder** (BUNDLE, rtcp-mux, VP8 only, `a=ice-lite`, fingerprint, `a=setup:passive`) | RFC 8829 §5.3, RFC 8839, RFC 8842 | Chrome `setRemoteDescription` succeeds |
| 3.3 | **ICE-lite**: answer Binding Requests (USERNAME check, integrity w/ your ice-pwd, USE-CANDIDATE) | RFC 8445 §7.3, §2.5 | 🎉 webrtc-internals: **ICE connected** |
| 3.4 | **Demux** one port: STUN / DTLS / RTP / RTCP by first byte | RFC 7983 §7 | Each packet routed to right handler |
| 3.5 | **DTLS** server via mbedTLS over your socket; verify remote fingerprint | RFC 6347 (skim), RFC 8842 | 🎉 webrtc-internals: **DTLS connected** |
| 3.6 | **DTLS-SRTP key export** | RFC 5764 §4.2 | Client/server master key + salt extracted |
| 3.7 | **SRTP decrypt**: key derivation (KDF), AES-128-CM, HMAC-SHA1-80 auth, ROC | RFC 3711 §3–4, App. B test vectors | Test vectors pass; valid RTP headers come out |
| 3.8 | **RTP parser** (header, CSRC, extensions, padding) | RFC 3550 §5 | Prints seq/ts/SSRC/PT stream |
| 3.9 | **VP8 depacketizer** → frames | RFC 7741 §4 | Keyframes detected |
| 3.10 | **IVF writer** | (32-byte file header + 12-byte frame header) | 🎉 `ffplay out.ivf` shows **your webcam** |
| 3.11 | **RTCP**: parse SR/RR/SDES, send RR, send PLI, handle NACK | RFC 3550 §6, RFC 4585 §6 | Keyframe on demand; loss reported |
| 3.12 | **SRTCP** encrypt/decrypt | RFC 3711 §3.4 | Chrome accepts your RTCP |
| 3.13 | **Send path**: IVF reader → VP8 packetizer → SRTP encrypt → pacing | RFC 7741, RFC 3550 §5.1 | 🎉 **Chrome plays your video** |
| 3.14 | **Jitter buffer** + **retransmission cache** (answer NACK) | RFC 3550 App. A.8 (jitter calc) | Smooth playback under Network Link Conditioner loss |
| 3.15 | Audio: Opus pass-through (RTP only, no decode) | RFC 7587 | Audio arrives in IVF/Ogg dump |

**Concepts:** offer/answer, BUNDLE, single-port multiplexing, DTLS role, SRTP keying,
RTP timestamps vs wall clock, keyframes, loss recovery (NACK vs PLI), jitter.

---

## Phase 4 — SFU  (~4 weeks)
*Phase 3 peer × N, plus a router.*

| # | Build | Read | Done when |
|---|---|---|---|
| 4.1 | Multi-peer: one socket, many ICE/DTLS sessions keyed by 5-tuple / ufrag | — | 2 browsers connected at once |
| 4.2 | **Forwarding table**: publisher SSRC → subscribers (decrypt, re-encrypt per peer) | — | 🎉 **Browser A sees Browser B via your SFU** |
| 4.3 | **Feedback routing**: PLI → publisher; NACK answered from cache | RFC 4585 | Late joiner gets picture immediately |
| 4.4 | **Renegotiation**: add/remove tracks as people join/leave | RFC 8829 §5 | 3–4 people room works |
| 4.5 | **Simulcast** receive (rid / MID header extensions) | RFC 8853, RFC 8285 | 3 layers arriving |
| 4.6 | **Layer switching**: rewrite seq/ts/picture-id per subscriber, switch on keyframe | RFC 7741 | Switch quality without glitch |
| 4.7 | **Bandwidth estimation**: REMB (simple), then TWCC | draft-alvestrand-rmcat-remb, draft-holmer-rmcat-transport-wide-cc | Throttled viewer auto-drops to low layer |

**Concepts:** SFU vs MCU vs mesh, why SFU must terminate SRTP, simulcast vs SVC,
congestion control.

---

## Phase 5 — Complete the picture (optional)

| # | Build | Read |
|---|---|---|
| 5.1 | **Full ICE agent** (gather, pair, check, nominate) using YOUR TURN server | RFC 8445 §5–8 |
| 5.2 | **Trickle ICE** | RFC 8838 |
| 5.3 | **SCTP minimal** (INIT/COOKIE, DATA, SACK — over DTLS) | RFC 9260, RFC 8261 |
| 5.4 | **DataChannel** (DCEP) | RFC 8831, RFC 8832 |
| 5.5 | **ESP32 port**: lwIP sockets, mbedTLS, camera → VP8/H.264 (hardware JPEG/H.264 on S3/P4) | ESP-IDF docs |

---

## Milestones

- [ ] Public IP printed by your own STUN client
- [ ] Chrome uses your STUN server
- [ ] Two browsers call through your TURN server
- [ ] ICE connected to your C++ peer
- [ ] DTLS connected
- [ ] Your webcam saved to `out.ivf`
- [ ] Chrome plays video sent by your C++ peer
- [ ] Two browsers talk through your SFU
- [ ] Simulcast layer switching works
- [ ] (optional) DataChannel chat
- [ ] (optional) ESP32 peer

---

## Reading list
- **webrtcforthecurious.com** — read the chapter matching each phase
- RFCs listed per step (only the cited sections)
- Wireshark display filters: `stun`, `dtls`, `rtp`, `rtcp`, `classicstun`
  (RTP: *Analyze → Enable heuristic → rtp_udp*)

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
