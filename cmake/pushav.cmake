# pushav.cmake — the Push AV line's targets (track C1 in webrtc.md).
#
# Included by the top-level CMakeLists.txt right after wr_base and BEFORE the
# WebRTC library `wr` is defined. Everything here may link wr_base and nothing
# else of ours. This file belongs to the Push AV line; the top-level file is
# shared with Track A and should rarely need to change again.
#
# Targets arrive step by step:
#   C1.1   wr_pushav (src/mp4/...), mp4_dump, tests_pushav
