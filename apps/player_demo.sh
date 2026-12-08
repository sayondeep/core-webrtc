#!/bin/bash
# player_demo.sh — after C1.22: watch our recording in a browser player (dash.js), live or as clips.
#
#   apps/player_demo.sh [live|clips] [seconds]        (default: live 300)
#
#   live   pushav records build-cmaf/base720.h264 as a camera, in real time, looping, for `seconds`
#          (DASH, 2 s segments). Paste the printed URL into the DASH-IF reference player
#          https://reference.dashif.org/dash.js/nightly/samples/dash-if-reference-player/index.html
#          while it runs: a live stream (type="dynamic"); when it ends the MPD becomes static.
#   clips  a triggered recording: clips at 2 s, 15 s and 30 s, each in clip_N/ — finished clips
#          play like files (paste clip_1/manifest.mpd ...).
#
# The pieces: h2_receiver (our DASH-IF receiver, HTTP/2 + TLS with the test certificates) stores into
# a folder; apps/serve_cors.py serves that folder to the browser (HTTP/1.1, CORS, Date exposed for
# the MPD's UTCTiming, manifests not cached); pushav is the recorder through its C interface.
# Use Chrome (an https page may fetch http://127.0.0.1 there). Ctrl-C stops everything.
# Tooling, not product.
set -u
cd "$(dirname "$0")/.."
mode="${1:-live}"
seconds="${2:-300}"
B=build-cmaf
T=$B/tls
OUT=$B/player_demo
for f in $B/h2_receiver $B/pushav $B/base720.h264; do
  [ -e "$f" ] || { echo "missing $f (build the recorder; see apps/pavs_check.py for base720.h264)"; exit 2; }
done
[ -f $T/ec_root.pem ] || python3 -I apps/gen_test_certs.py --pem $T >/dev/null
rm -rf "${OUT:?}"
mkdir -p "$OUT"

pids=()
stop() {
  for p in "${pids[@]}"; do kill "$p" 2>/dev/null; done
  wait 2>/dev/null
  echo "stopped."
}
trap stop EXIT INT TERM

$B/h2_receiver 8541 --out "$OUT" --point /up/ --tls --cert $T/ec_server.pem --key $T/ec_server.key \
  --client-ca $T/ec_root.pem >"$OUT/receiver.log" 2>&1 &
pids+=($!)
python3 -I apps/serve_cors.py "$OUT" --port 8090 >"$OUT/serve.log" 2>&1 &
pids+=($!)
sleep 0.5

args=(--interface dash --segment-ms 2000 --seconds "$seconds" --ca $T/ec_root.pem --cert $T/client_chain.pem --key $T/client.key)
if [ "$mode" = clips ]; then
  args+=(--triggered --clip-folders --clip 2:6 --clip 15:8 --clip 30:10)
  echo "clips at 2 s (6 s long), 15 s (8 s) and 30 s (10 s); when a clip has ended, paste:"
  echo "    http://127.0.0.1:8090/up/clip_1/manifest.mpd   (clip_2, clip_3 likewise)"
else
  echo "live for $seconds s — paste now:"
  echo "    http://127.0.0.1:8090/up/manifest.mpd"
fi
echo "player: https://reference.dashif.org/dash.js/nightly/samples/dash-if-reference-player/index.html"
echo "logs: $OUT/*.log — Ctrl-C to stop"
$B/pushav $B/base720.h264 https://127.0.0.1:8541/up/ "${args[@]}" | grep -E "clip|stopped|done|FAILED|LOST|waiting"
echo "recording finished; the files stay served until Ctrl-C."
# Wait in the background: bash runs a trap only after a FOREGROUND command ends — a foreground
# `sleep 3600` would hold off Ctrl-C (and kill) for up to an hour.
while true; do sleep 3600 & wait $!; done
