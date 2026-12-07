#!/usr/bin/env bash
# ingest_push.sh — Step C1.15d: replay what cmaf_ingest wrote to a real receiver.
#
#   apps/ingest_push.sh <out_dir> <publishing_point_url>
#
#   <out_dir>/uploads.txt   one request per line (cmaf_ingest): number, method, path,
#                           content type, body file, then extra headers ("Name: value")
#   <publishing_point_url>  where the receiver takes uploads, e.g.
#                           http://livesim2:8080/upload/chan1/   (every path is appended)
#
# One curl request per line, in order — as the session made them. Prints each
# status and stops at the first answer that is not 2xx, as the session would
# (DASH-IF §5.3: retrying is the sender's business; this tool does not retry).
#
# Tooling, not product: the recorder's own sender is HTTP/2 (C1.16–C1.19).

set -euo pipefail
[ $# -eq 2 ] || { echo "usage: $0 <out_dir> <publishing_point_url>" >&2; exit 2; }
dir=$1
url=${2%/}
[ -f "$dir/uploads.txt" ] || { echo "$dir/uploads.txt not found (run cmaf_ingest first)" >&2; exit 2; }

sent=0
while IFS=$'\t' read -r number method path type body rest; do
  args=(-sS -o /dev/null -w '%{http_code}' -X "$method" --data-binary "@$dir/$body")
  [ -n "$type" ] && args+=(-H "Content-Type: $type")
  if [ -n "${rest:-}" ]; then
    IFS=$'\t' read -r -a headers <<< "$rest"
    for h in "${headers[@]}"; do args+=(-H "$h"); done
  fi
  code=$(curl "${args[@]}" "$url/$path") || code=000
  printf '%4s  %-4s %-44s %s\n' "$number" "$method" "$path" "$code"
  case $code in
    2??) sent=$((sent + 1)) ;;
    *) echo "stopped: request $number answered $code" >&2; exit 1 ;;
  esac
done < "$dir/uploads.txt"
echo "$sent requests, all accepted"
