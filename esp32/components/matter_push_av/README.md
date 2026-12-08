# matter_push_av — Matter's Push AV Stream Transport on a camera

Step C1.25 of `webrtc.md`. The cluster's delegate and trigger logic are
connectedhomeip's; recording and uploading are the CMAF recorder's
(`esp32/components/cmaf_recorder`, generic: it never names Matter).

## What is whose

| Folder | From | What |
|---|---|---|
| `upstream/` | connectedhomeip `examples/camera-app` at `99a81bd32` | `PushAvStreamTransportManager` (the cluster delegate), `PushAVTransport` (triggers, clip lengths, blind periods, sessions, events), `Transport`, `MediaController` |
| `upstream/tls/` | connectedhomeip `examples/all-clusters-app/all-clusters-common` at `99a81bd32` | the reference TLS Certificate Management and TLS Client Management delegates |
| `adapters/` | ours | `PushAVClipRecorder`, `PushAVUploader`: upstream's interfaces, backed by `wr::recorder::RecorderControl` |
| `push_av_camera.*` | ours | `add()` (the Push AV cluster on the camera endpoint, the two TLS clusters on the root endpoint), `video_frame()`, `start_clock()` (SNTP), a `MediaController` for one encoder |
| `examples/matter_push_av` (repo root) | ours | Matter's names, manifests and sessions as a profile of the recorder |

Not copied: upstream's `pushav-clip-recorder.cpp` (FFmpeg, files in `/tmp`),
`pushav-uploader.cpp` (libcurl) and `pushav-prerollbuffer.cpp`.

## Changes to the upstream files

Every change is marked `// CoreRTC:` in the source. To update: copy the new
upstream files over these and re-apply the marked changes.

`pushav-transport.{h,cpp}`
1. No `<filesystem>`: no `/tmp` directory is made or removed.
2. `mClipInfo.mCMAFInterface` is set from the transport options (upstream always wrote DASH).
3. A session takes its number when it begins (`StartRecordingAndStreaming`, the
   five-minute split), not with its first media packet. Upstream reported the old
   number in PushTransportBegin and the new one in PushTransportEnd while the
   recorder wrote under the old one; now the events and the uploaded
   `session_N/` agree. `mSessionNumber` starts at 0 (the first session is 1).
4. Inactive calls `mRecorder->Abort()` before destroying the recorder (stop now).
5. The five-minute split calls `mRecorder->EndSession()`: the session is closed
   properly and no PushTransportEnd is sent (the transport goes on).
6. `SendVideo` / `SendAudio` call `PushPacket` under `mRecorderMutex` (Matter's
   thread may destroy the recorder meanwhile).
7. A trigger that reaches a transport without a recorder is logged (upstream: silent).

`push-av-stream-manager.cpp`
1. `ValidateZoneId`, `ValidateMotionZoneListSize`: no Zone Management cluster yet.
2. `IsCMAFInterfaceSupported`: HLS too.
3. `PersistentAttributesLoadedCallback` (boot): each stored transport gets its TLS endpoint's
   certificates (`mLoadTLSCertsForRestore`, filled by `push_av_camera.cpp` from the TLS clusters) and
   its stored TransportStatus. Upstream re-allocated it Inactive and without certificates: after a
   reboot the controller's triggers were accepted and nothing recorded (found with SmartThings).

`tls/tls-certificate-management-instance.cpp`, `tls/tls-client-management-instance.cpp`
1. esp-matter's integration (`TlsCertificateManagement::SetDelegate` ... per endpoint) in place of the SDK's `CodegenIntegration.h`.
2. ONE certificate table for both clusters and Push AV (`tls/tls-certificate-table.h`): upstream made one per file.

Ours, in `push_av_camera.cpp`: the TLS clusters are created with `MaxRootCertificates` /
`MaxClientCertificates` = 5 (the spec's minimum, which the SDK aborts below; esp-matter's default is 2).

## Tested

connectedhomeip's `TC_PAVST_2_x` against the camera on the P4: 2_1, 2_2, 2_4–2_10 and 2_14 pass
(2_3: a test-script bug, it reads Zone Management unconditionally; 2_15 needs zones). A manually
triggered 10 s clip into `push_av_server` in strict mode: every upload accepted, Interface-1 and
Interface-2 DASH. SmartThings (C1.25c): clips recorded and played in the app, also with three live
viewers at once; the transport restored after a reboot. Matter-over-TCP needs a local patch in esp-matter's connectedhomeip (an atomic Inet
endpoint reference count): without it the SDK's TCP code crashed about once every three tests.

## Options (`matter_push_av_camera::Options`, `include/push_av_camera.h`)

| Option | Default | What |
|---|---|---|
| `upstream_style` | on | segments and MPD as upstream's Linux camera (FFmpeg) uploads them: a `sidx` per segment, `mimeType` on the Representation, and (with `upstream_nominal`) the last MPD with one nominal duration. SmartThings plays clips only like this (C1.25c). Off: the Matter spec's form |
| `upstream_nominal` | on | with `upstream_style`: one nominal duration in the last MPD — only when every segment starts within a frame of its place, else the timeline |
| `keyframes_at_segments`, `keyframe_lead_ms` | on, 80 ms | a keyframe asked for ahead of every segment boundary of a clip, so segments lie on their grid (the encoder is shared: live viewers get these keyframes too) |
| `resend_budget` | 8 MB | unsent and unanswered segments kept (PSRAM, only while the uplink is behind); past it a segment becomes a grey filler. 8 MB holds a 10 s clip at 4 Mbit/s with live view on 2.4 GHz |
| `reference_server` | off | every adaptation to connectedhomeip's `push_av_server` (certification only) |

Also needed on the P4: software GCM (`# CONFIG_MBEDTLS_HARDWARE_GCM is not set`, in the camera's board
defaults) — the P4's hardware GCM sometimes returns ciphertext for a short decrypt while the tag
verifies, and TLS then drops the connection (C1.25c).

## Not yet

- The client key is the SDK table's (raw, in Matter storage). C1.25b: a table whose key stays in PSA,
  on the chip that uploads (the split rule).
- Session numbers kept across reboots (the spec asks for it; upstream does not either).
- Audio (C1.28), pre-roll (C1.21), motion zones (no Zone Management cluster).
- The stream a transport names is not what gets recorded: there is one encoder,
  and every recording transport gets its frames (Step 41).
- Split architecture: the control side's calls go through `RecorderControl`, but
  upstream's transport is driven by media packets (`SendVideo`) — it notices a
  finished clip and counts a session's five minutes there. A control side
  without frames needs a tick instead.
