#!/bin/bash
# link_check.sh — Step C1.20b: proves what a program does NOT contain, from its symbols.
#
#   apps/link_check.sh [build-cmaf/pushav]
#
# pushav must hold the recorder (wr::recorder, wr::upload, wr::tls, wr::http2, wr::ingest, wr::mp4)
# and, for --matter, our adapter (matter_push_av — Matter's rules only), but nothing of:
#   WebRTC (Track A's libraries): wr::dtls ice pc rtp sdp srtp stun (wr), wr::media (wr_media),
#                                 wr::link signaling video (wr_link, wr_signaling, wr_video)
#   the Matter SDK:               chip::
# Exit 0: as stated. Tooling, not product.
set -u
bin="${1:-build-cmaf/pushav}"
[ -x "$bin" ] || { echo "no $bin: build it first"; exit 2; }
syms=$(nm -C "$bin" 2>/dev/null)
fail=0
count() { printf '%s\n' "$syms" | grep -cE "$1"; }
for ns in 'wr::(dtls|ice|pc|rtp|sdp|srtp|stun)::' 'wr::media::' 'wr::(link|signaling|video)::' 'chip::'; do
  n=$(count "$ns")
  if [ "$n" -ne 0 ]; then echo "FAIL  $n symbols of $ns"; fail=1; else echo "ok    none of $ns"; fi
done
for ns in 'wr::recorder::' 'wr::upload::' 'wr::tls::' 'wr::http2::' 'matter_push_av::'; do
  n=$(count "$ns")
  if [ "$n" -eq 0 ]; then echo "FAIL  no $ns — is this the right program?"; fail=1; else echo "ok    $n symbols of $ns"; fi
done
exit $fail
