# The WebRTC stack as an ESP-IDF component — the SAME sources the desktop
# CMakeLists.txt builds. Nothing is copied or forked: if it builds here and on
# macOS, the platform layer did its job.
#
# Step C1.0: platform, core and crypto moved to the component wr_base, which
# the CMAF recorder shares. Apps keep asking for `wr` and get both.

set(WR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    ${WR_ROOT}/src/stun/message.cpp
    ${WR_ROOT}/src/http/http.cpp
    ${WR_ROOT}/src/ws/websocket.cpp
    ${WR_ROOT}/src/ws/server.cpp
    ${WR_ROOT}/src/ws/client.cpp           # Step R4a: WebSocket client side
    ${WR_ROOT}/src/sdp/sdp.cpp
    ${WR_ROOT}/src/sdp/negotiate.cpp
    ${WR_ROOT}/src/ice/credentials.cpp
    ${WR_ROOT}/src/ice/candidate.cpp
    ${WR_ROOT}/src/ice/gatherer.cpp
    ${WR_ROOT}/src/ice/mdns.cpp
    ${WR_ROOT}/src/rtp/bitrate_controller.cpp
    ${WR_ROOT}/src/ice/agent.cpp
    ${WR_ROOT}/src/pc/peer_connection.cpp
    ${WR_ROOT}/src/pc/local_streamer.cpp
    ${WR_ROOT}/src/harness/ws_signaling.cpp
    ${WR_ROOT}/src/aws/sigv4.cpp           # Step R2: AWS SigV4 for KVS signaling
    ${WR_ROOT}/src/http/https_client.cpp   # Step R3b: HTTPS on the event loop
    ${WR_ROOT}/src/aws/roots.cpp           # Step R3b: Amazon Root CA 1
    ${WR_ROOT}/src/kvs/control_plane.cpp   # Step R3c: KVS signaling control plane
    ${WR_ROOT}/src/net/tls_stream.cpp      # Step R4b: a TLS connection that stays open
    ${WR_ROOT}/src/kvs/messages.cpp        # Step R4b: the channel's URL and messages
    ${WR_ROOT}/src/kvs/signaling_channel.cpp  # Step R4b: the channel's WebSocket
    ${WR_ROOT}/src/kvs/master_signaling.cpp   # Step R5a: KVS viewers <-> our sessions
    ${WR_ROOT}/src/pc/messages.cpp
    ${WR_ROOT}/src/pc/wire.cpp
    ${WR_ROOT}/src/pc/bridge.cpp
    ${WR_ROOT}/src/link/link.cpp
    ${WR_ROOT}/src/link/tcp_link.cpp
    ${WR_ROOT}/src/ice/demux.cpp
    ${WR_ROOT}/src/dtls/certificate.cpp
    ${WR_ROOT}/src/dtls/transport.cpp
    ${WR_ROOT}/src/dtls/prf.cpp
    ${WR_ROOT}/src/dtls/srtp_keys.cpp
    ${WR_ROOT}/src/srtp/session_keys.cpp
    ${WR_ROOT}/src/srtp/replay.cpp
    ${WR_ROOT}/src/srtp/srtp.cpp
    ${WR_ROOT}/src/rtp/rtp.cpp
    ${WR_ROOT}/src/rtp/h264_packetizer.cpp
    ${WR_ROOT}/src/rtp/h264_depacketizer.cpp
    ${WR_ROOT}/src/rtp/video_sender.cpp
    ${WR_ROOT}/src/rtp/pcap.cpp
    ${WR_ROOT}/src/rtp/pacer.cpp
    ${WR_ROOT}/src/rtp/rtcp.cpp
    ${WR_ROOT}/src/rtp/receive_stats.cpp
    ${WR_ROOT}/src/rtp/rtcp_reporter.cpp
    ${WR_ROOT}/src/rtp/keyframe_requests.cpp
    ${WR_ROOT}/src/rtp/packet_history.cpp
    ${WR_ROOT}/src/rtp/nack_tracker.cpp
    ${WR_ROOT}/src/video/color.cpp
    ${WR_ROOT}/src/video/layout.cpp
    ${WR_ROOT}/src/video/pattern.cpp
    ${WR_ROOT}/src/video/transform.cpp
    ${WR_ROOT}/src/video/spatial.cpp
    ${WR_ROOT}/src/video/motion.cpp
  INCLUDE_DIRS
    ${WR_ROOT}/src
  # REQUIRES (public): whoever requires wr also sees wr_base's headers.
  REQUIRES
    wr_base
    wr_media    # Step 30: frames and the frame bus (30b packetises them)
  PRIV_REQUIRES
    lwip        # src/stun/message.cpp uses the socket address headers
)
