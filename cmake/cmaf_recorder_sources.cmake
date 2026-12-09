# cmaf_recorder_sources.cmake — the CMAF recorder's file lists, in ONE place.
#
# Read by three builds, so a new step edits only this file:
#   cmake/cmaf_recorder.cmake         desktop library, tools, tests
#   esp32/components/cmaf_recorder    the library as an ESP-IDF component
#   esp32/unit_tests/main             the tests on the P4, data files in flash
#
# Paths are relative to the repository root. Plain set() only: ESP-IDF reads
# component files in a script mode where targets do not exist.

# The recorder library.
set(CMAF_RECORDER_SOURCES
  # C1.1 — MP4 box reader
  src/mp4/box.cpp
  # C1.2 — H.264 in MP4 (avcC, length prefixes) and the classic sample tables
  src/mp4/avc.cpp
  src/mp4/sample_table.cpp
  # C1.3 — fragments (moof, traf, tfhd, tfdt, trun)
  src/mp4/fragment.cpp
  # C1.5 — the CMAF rules
  src/mp4/cmaf.cpp
  # C1.6 — HLS playlists
  src/hls/playlist.cpp
  # C1.7 — DASH manifests (and the little XML they need)
  src/dash/xml.cpp
  src/dash/mpd.cpp
  # C1.8 — writing: the init segment (box_writer.h is header-only)
  src/mp4/init_segment.cpp
  # C1.9 — writing: moof + mdat
  src/mp4/fragment_writer.cpp
  # C1.10 — writing: segments and chunks
  src/mp4/segmenter.cpp
  # C1.11 — writing: HLS playlists
  src/hls/playlist_writer.cpp
  # C1.12 — writing: DASH manifests
  src/dash/mpd_writer.cpp
  # C1.15b — DASH-IF Live Media Ingest: what to upload, in which order
  src/ingest/ingest.cpp
  # C1.15c2 — filler pictures for input loss (P_Skip, grey IDR)
  src/mp4/filler.cpp
  # C1.16 — HTTP/2: frames and the connection rules (sans I/O)
  src/http2/frame.cpp
  src/http2/connection.cpp
  # C1.17 — HPACK (tables generated from RFC 7541 by apps/gen_hpack_tables.py)
  src/http2/hpack.cpp
  # C1.18a — well-formed HTTP/2 messages (pseudo-headers, connection fields)
  src/http2/message.cpp
  # C1.18b — the HTTP/2 upload client (requests, body writes, backpressure, cancel)
  src/http2/client.cpp
  # C1.18c — a DASH-IF receiving entity's checks (sans I/O)
  src/ingest/receiver.cpp
  # C1.19a — TLS sessions (mbedTLS), sans I/O: src/tls/session.cpp, now in wr_base
  # (Step R3b: the KVS signaling client uses it too; the recorder gets it from wr_base)
  # C1.19b — a device's own key (PSA), signing request, nonce signature
  src/tls/keys.cpp
  # C1.20a — the uploader: ordered, resending uploads over one TLS + HTTP/2 connection
  src/upload/uploader.cpp
  src/upload/socket_driver.cpp
  # C1.20b — the recorder: frames in (any thread), uploads out; the producer interface
  src/ingest/producer.cpp
  src/recorder/recorder.cpp
  src/recorder/cmaf_recorder_c.cpp
  # C1.25a — recorders driven from a control side (in-process now, across a link in the split)
  src/recorder/recorder_control.cpp
)

# Matter's Push AV, an example on top of the library (C1.15e): its own target
# (cmaf_matter). Its adapter is also compiled into the unit tests below, so
# Matter's rules are tested on the Mac and the P4 like the rest.
set(CMAF_MATTER_SOURCES
  examples/matter_push_av/matter_push_av.cpp
  examples/matter_push_av/client_certificates.cpp
  examples/matter_push_av/matter_profile.cpp
)

# Unit tests (also compiled into ./build/tests and the P4 test app).
set(CMAF_RECORDER_TEST_SOURCES
  tests/test_mp4.cpp
  tests/test_mp4_tables.cpp
  tests/test_mp4_fragments.cpp
  tests/test_mp4_cmaf.cpp
  tests/test_hls.cpp
  tests/test_dash.cpp
  tests/test_mp4_writer.cpp
  tests/test_mp4_segmenter.cpp
  tests/test_hls_writer.cpp
  tests/test_dash_writer.cpp
  tests/test_ingest.cpp
  tests/test_mp4_filler.cpp
  tests/test_matter_push_av.cpp
  tests/test_http2.cpp
  tests/test_hpack.cpp
  tests/test_http2_streams.cpp
  tests/test_http2_client.cpp
  tests/test_receiver.cpp
  tests/test_tls.cpp
  tests/test_tls_keys.cpp
  tests/test_matter_client_certificates.cpp
  tests/test_uploader.cpp
  tests/test_recorder.cpp
  # the example's adapter, tested like the rest (see CMAF_MATTER_SOURCES)
  examples/matter_push_av/matter_push_av.cpp
  examples/matter_push_av/client_certificates.cpp
  examples/matter_push_av/matter_profile.cpp
)

# Files in tests/data the tests read (embedded into flash on the P4).
set(CMAF_RECORDER_TEST_DATA
  chrome_fragmented.mp4
  classic_small.mp4
  chrome_6_fragments.mp4
  dash_bbb_init.mp4
  dash_bbb_seg_1.m4s
)
