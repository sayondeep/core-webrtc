cmake_minimum_required(VERSION 3.16)
project(webrtc_from_scratch C CXX)   # C: Mbed TLS (Step 19)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)   # helps the IDE jump around the code

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)            # debug symbols: step through every byte in lldb
endif()

# Step 19 — Mbed TLS, the one library. Included before our own compiler flags,
# so they do not apply to its C code. Sets WR_MBEDTLS_LIBS.
include(cmake/mbedtls.cmake)

add_compile_options(-Wall -Wextra -Wpedantic)

# Step 8 — build exactly like ESP-IDF does by default, so anything that would
# break on the ESP32 breaks HERE first.
add_compile_options(-fno-exceptions -fno-rtti)

# Step C1.0 — two lines of work share one base.
#
#   wr_base     platform layer, sockets, event loop, byte helpers, hashes:
#               everything that is not WebRTC
#   wr             the WebRTC stack                    (Track A)  -> needs wr_base
#   cmaf_recorder  the CMAF recorder: fMP4, HLS, DASH, upload (C1, the Push AV line;
#                  cmake/cmaf_recorder.cmake)                       -> needs wr_base ONLY
#
# The arrows are the rule: the recorder never links WebRTC code, so any other
# stack can use it. The linker enforces it — see CMAF_RECORDER_ONLY below.
add_library(wr_base STATIC
  # Step 8 — platform layer (POSIX here, ESP-IDF on device)
  src/platform/platform.cpp
  # Step 1 — UDP + event loop
  src/core/socket.cpp
  src/core/loop.cpp
  # Step 6 — CRC-32
  src/crypto/crc32.cpp
  # Step 7 — SHA-1, HMAC-SHA1
  src/crypto/sha1.cpp
  src/crypto/hmac.cpp
  # Step 10 — TCP
  src/core/tcp.cpp
  # Step 11 — base64
  src/core/base64.cpp
  # Step 14 — JSON reader
  src/core/json.cpp
  # Step 19 — the crypto library: start-up, SHA-256
  src/crypto/psa_init.cpp
  src/crypto/sha256.cpp
  # Step 22 — the AES-128 block cipher (SRTP builds counter mode on it)
  src/crypto/aes.cpp
  # C1.19a — TLS sessions (mbedTLS), sans I/O. Written for the CMAF recorder's
  # uploads; moved here in Step R3b so the KVS signaling client (HTTPS to AWS)
  # can use it without linking the recorder.
  src/tls/session.cpp
  # Step 26 — H.264's bit-level syntax: u(n), Exp-Golomb ue/se/te (the CMAF
  # recorder reads SPS fields with it too, so it lives here, below wr)
  src/h264/bits.cpp
  # Step 27 — NAL units, emulation prevention, SPS, PPS, slice headers, access units
  src/h264/nal.cpp
  src/h264/sps.cpp
  src/h264/pps.cpp
  src/h264/slice.cpp
  src/h264/access_unit.cpp
  # Step 28 — our own encoder: SPS/PPS writers, I_PCM and skipped macroblocks
  src/h264/pcm_encoder.cpp
  # Step 29 — stream statistics: bitrate, keyframe spikes, reordering, RTP packets per frame
  src/h264/stats.cpp
)
target_include_directories(wr_base PUBLIC src)
# PUBLIC: every library of ours can use Mbed TLS (wr for DTLS and SRTP, the
# CMAF recorder for its TLS client).
target_link_libraries(wr_base PUBLIC ${WR_MBEDTLS_LIBS})
# Step 30a — platform::start_thread(): std::thread needs -pthread on Linux
# (macOS has it built in).
find_package(Threads REQUIRED)
target_link_libraries(wr_base PUBLIC Threads::Threads)

# Step 30a — the media library: encoded frames, the frame bus, media sources
# (file, our encoder in its own thread; the P4 camera in Step 37). Below `wr`
# and needing only wr_base, so the CMAF recorder can take frames from the same
# bus without linking any WebRTC code.
add_library(wr_media STATIC
  src/media/frame.cpp
  src/media/frame_bus.cpp
  src/media/file_source.cpp
  src/media/encoder_source.cpp
  src/media/camera_source.cpp   # Step 37: a camera with a hardware encoder
)
target_link_libraries(wr_media PUBLIC wr_base)

# The CMAF recorder's targets (library, tools, tests; the Push AV line). They are defined
# before `wr` exists, so they cannot link it by accident.
include(cmake/cmaf_recorder.cmake)

# Build the CMAF recorder alone, in its own folder, with no WebRTC code at all:
#
#   cmake -B build-cmaf -DCMAF_RECORDER_ONLY=ON && cmake --build build-cmaf -j
#
# Two uses: proof that the recorder stands alone (CI runs this), and a build
# that does not break while Track A's sources are in the middle of an edit.
option(CMAF_RECORDER_ONLY "Build only wr_base and the CMAF recorder targets" OFF)
if(CMAF_RECORDER_ONLY)
  return()
endif()

# The link protocol, alone (split, 2026-12-05): the messages between the
# signaling part and the streaming part (pc/messages.h), their byte format
# (pc/wire), the bridges and the links. Plain data and framing — no WebRTC.
# Defined before `wr`, so it cannot link the stack by accident: a program that
# only SPEAKS the protocol (the signaling side, on a small chip) needs this and
# wr_base, nothing else.
add_library(wr_link STATIC
  src/pc/messages.cpp
  src/pc/wire.cpp
  src/pc/bridge.cpp
  src/link/link.cpp
  src/link/tcp_link.cpp
)
target_link_libraries(wr_link PUBLIC wr_base)

# The signaling side over the web: HTTP (Step 10), WebSocket (Step 11), and the
# WebSocket signaling part (JSON to the page, Messages to the streamer).
add_library(wr_signaling STATIC
  src/http/http.cpp
  src/ws/websocket.cpp
  src/ws/server.cpp
  src/ws/client.cpp        # Step R4a: the client side (handshake, masking), sans I/O
  src/harness/ws_signaling.cpp
  # Step R2 — AWS Signature Version 4, for the KVS signaling service (RainMaker camera)
  src/aws/sigv4.cpp
  # Step R3b — HTTPS (our TLS + HTTP/1.1) on the event loop; the root AWS chains to
  src/http/https_client.cpp
  src/aws/roots.cpp
  # Step R3c — our client for the KVS signaling service's control plane
  src/kvs/control_plane.cpp
  # Step R4b — a TLS connection that stays open; the KVS channel's URL, messages and WebSocket
  src/net/tls_stream.cpp
  src/kvs/messages.cpp
  src/kvs/signaling_channel.cpp
  # Step R5a — KVS viewers <-> our sessions (the signaling part of a KVS master)
  src/kvs/master_signaling.cpp
)
target_link_libraries(wr_signaling PUBLIC wr_link)

# Raw video (Step 23 onwards: YUV frames, test pictures, layouts). Pictures,
# not networking: links only wr_base, so encoders, analyzers and the CMAF
# recorder can use it without the stack.
add_library(wr_video STATIC
  src/video/color.cpp
  src/video/layout.cpp
  src/video/pattern.cpp
  # Step 24 — the 4x4 integer transform, quantisation, PSNR
  src/video/transform.cpp
  src/video/spatial.cpp
  # Step 25 — motion search, I and P frames
  src/video/motion.cpp
)
target_link_libraries(wr_video PUBLIC wr_base)

# The WebRTC stack: one static library that grows step by step.
add_library(wr STATIC
  # Step 3 — STUN message parsing
  src/stun/message.cpp
  # Step 10 — HTTP, Step 11 — WebSocket: in wr_signaling (above)
  # Step 13 — SDP parser
  src/sdp/sdp.cpp
  # Step 14 — SDP answer, ICE credentials
  src/sdp/negotiate.cpp
  src/ice/credentials.cpp
  # Step 15 — ICE candidates and gathering
  src/ice/candidate.cpp
  src/ice/gatherer.cpp
  src/ice/mdns.cpp
  src/rtp/bitrate_controller.cpp
  # Step 16 — connectivity checks
  src/ice/agent.cpp
  # Step 17a — PeerConnection API, the streaming part (the WebSocket signaling
  # part is in wr_signaling; Step 17b's wire encoding, links, bridges in wr_link)
  src/pc/peer_connection.cpp
  src/pc/local_streamer.cpp
  # Step 18 — which packet is which on the one port
  src/ice/demux.cpp
  # Step 19 — the DTLS certificate and its fingerprint
  src/dtls/certificate.cpp
  # Step 20 — the DTLS handshake
  src/dtls/transport.cpp
  # Step 21 — the TLS PRF and the SRTP keys
  src/dtls/prf.cpp
  src/dtls/srtp_keys.cpp
  # Step 22 — SRTP and SRTCP: key derivation, AES-CM, HMAC-SHA1-80, ROC, replay window
  src/srtp/session_keys.cpp
  src/srtp/replay.cpp
  src/srtp/srtp.cpp
  # Step 30b — RTP: header, H.264 packetiser and depacketiser (RFC 6184),
  # one viewer's video sender (encrypt while copying), .pcap files
  src/rtp/rtp.cpp
  src/rtp/h264_packetizer.cpp
  src/rtp/h264_depacketizer.cpp
  src/rtp/video_sender.cpp
  src/rtp/pcap.cpp
  # Step 31 — pacing
  src/rtp/pacer.cpp
  # Step 32 — RTCP: packets, a receiver's statistics, a sender's reports
  src/rtp/rtcp.cpp
  src/rtp/receive_stats.cpp
  src/rtp/rtcp_reporter.cpp
  # Step 33 — keyframe requests (PLI, FIR), rate-limited
  src/rtp/keyframe_requests.cpp
  # Step 34 — NACK: the packet history (sender), the NACK tracker (receiver)
  src/rtp/packet_history.cpp
  src/rtp/nack_tracker.cpp
)
# PUBLIC: whoever links wr also gets wr_base and its include path (src/), and
# the signaling side and the link protocol (the "together" programs use both).
target_link_libraries(wr PUBLIC wr_signaling wr_link wr_video wr_media wr_base)

# Unit tests (tiny home-made framework in tests/test.h). Run: ./build/tests
add_executable(tests
  tests/test_main.cpp
  tests/test_data_files.cpp
  tests/test_stun.cpp
  tests/test_crypto.cpp
  tests/test_http.cpp
  tests/test_ws.cpp
  tests/test_sdp.cpp
  tests/test_json.cpp
  tests/test_negotiate.cpp
  tests/test_ice.cpp
  tests/test_ice_agent.cpp
  tests/test_pc.cpp
  tests/test_split.cpp
  tests/test_sessions.cpp
  tests/test_mdns.cpp
  tests/test_bitrate.cpp
  tests/test_demux.cpp
  tests/test_dtls_cert.cpp
  tests/test_dtls.cpp
  tests/test_dtls_keys.cpp
  tests/test_srtp.cpp
  tests/test_video.cpp
  tests/test_transform.cpp
  tests/test_motion.cpp
  tests/test_bits.cpp
  tests/test_h264.cpp
  tests/test_pcm_encoder.cpp
  tests/test_h264_stats.cpp
  tests/test_media.cpp
  tests/test_rtp.cpp
  tests/test_video_send.cpp
  tests/test_rtcp.cpp
  tests/test_keyframes.cpp
  tests/test_nack.cpp
  tests/test_camera_source.cpp
  tests/test_sigv4.cpp
  tests/test_kvs_control.cpp
  tests/test_ws_client.cpp
  tests/test_kvs_signaling.cpp
  tests/test_kvs_master.cpp
  # the CMAF recorder's tests (the list lives in cmake/cmaf_recorder_sources.cmake)
  ${CMAF_RECORDER_TEST_SOURCES}
)
target_link_libraries(tests wr cmaf_recorder)
# Tests read real captures (e.g. a Chrome offer) from tests/data.
target_compile_definitions(tests PRIVATE WR_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/data")

# Runnable programs, one per step.
add_executable(udp_echo apps/udp_echo.cpp)     # Step 1
target_link_libraries(udp_echo wr)

add_executable(stun_probe apps/stun_probe.cpp) # Step 2, 3
target_link_libraries(stun_probe wr)

add_executable(stun_server apps/stun_server.cpp) # Step 4
target_link_libraries(stun_server wr)

add_executable(http_server apps/http_server.cpp) # Step 10
target_link_libraries(http_server wr)

add_executable(ws_echo_server apps/ws_echo_server.cpp) # Step 11
target_link_libraries(ws_echo_server wr)

add_executable(signaling_server apps/signaling_server.cpp) # Step 12
target_link_libraries(signaling_server wr)

add_executable(sdp_dump apps/sdp_dump.cpp) # Step 13
target_link_libraries(sdp_dump wr)

add_executable(peer apps/peer.cpp) # Step 14 onwards: our C++ WebRTC peer (signaling + streamer together)
target_link_libraries(peer wr)

add_executable(dtls_cert apps/dtls_cert.cpp) # Step 19: the DTLS certificate and its fingerprint
target_link_libraries(dtls_cert wr)

add_executable(dtls_keys apps/dtls_keys.cpp) # Step 21: one handshake over UDP, the SRTP keys (check against OpenSSL)
target_link_libraries(dtls_keys wr)

add_executable(yuv_pattern apps/yuv_pattern.cpp) # Step 23: raw YUV 4:2:0 frames of a moving test pattern
target_link_libraries(yuv_pattern wr_video)
add_executable(transform_lab apps/transform_lab.cpp) # Step 24: one frame through the 4x4 transform at several QPs
target_link_libraries(transform_lab wr_video)
add_executable(motion_lab apps/motion_lab.cpp) # Step 25: motion search, a GOP of I and P frames, a lost macroblock
target_link_libraries(motion_lab wr_video)
add_executable(bits_lab apps/bits_lab.cpp) # Step 26: Exp-Golomb codes bit by bit; the first fields of a real SPS
target_link_libraries(bits_lab wr_base)
add_executable(h264_info apps/h264_info.cpp) # Step 27: what is inside an H.264 file, frame by frame
target_link_libraries(h264_info wr_base)
add_executable(h264_encode apps/h264_encode.cpp) # Step 28: our own H.264 encoder (I_PCM + skipped macroblocks)
target_link_libraries(h264_encode wr_video)
add_executable(encoder_lab apps/encoder_lab.cpp) # Step 29: one clip through x264 (ffmpeg) at many settings, measured
target_link_libraries(encoder_lab wr_base)
add_executable(media_lab apps/media_lab.cpp) # Step 30a: sources, the frame bus, sinks joining and leaving, post()
target_link_libraries(media_lab wr_media wr_video)
add_executable(rtp_pcap apps/rtp_pcap.cpp) # Step 30b: frames -> RTP packets -> a .pcap for Wireshark, checked by depacketizing
target_link_libraries(rtp_pcap wr)
add_executable(https_request apps/https_request.cpp) # Step R3b: one HTTPS request through our TLS + HTTP client
target_link_libraries(https_request wr_signaling)   # the signaling side only: no WebRTC code

# Step 17b — the same two parts as two programs, joined by a TCP link
add_executable(signaling apps/signaling.cpp)
# wr_signaling only: the signaling program speaks the web and the link
# protocol and links no WebRTC code. If its side starts using the stack, this
# link fails.
target_link_libraries(signaling wr_signaling)
add_executable(streamer apps/streamer.cpp)
target_link_libraries(streamer wr)
