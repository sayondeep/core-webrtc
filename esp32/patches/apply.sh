#!/bin/bash
# apply.sh — apply our patches to the SDKs the ESP apps build against (esp32/patches/README.md).
#   esp32/patches/apply.sh [ESP_MATTER_PATH]      (default: $ESP_MATTER_PATH)
# Each patch is applied once: one already in place is reported and left alone; one that does not
# fit (another SDK version) stops the script without changing anything.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
esp_matter="${1:-${ESP_MATTER_PATH:-}}"
[ -n "$esp_matter" ] || { echo "ESP_MATTER_PATH is not set (or pass the esp-matter folder)"; exit 2; }
chip="$esp_matter/connectedhomeip/connectedhomeip"
[ -d "$chip/src/inet" ] || { echo "no connectedhomeip under $chip"; exit 2; }

for p in "$here"/connectedhomeip/*.patch; do
  name="$(basename "$p")"
  if git -C "$chip" apply --reverse --check "$p" 2>/dev/null; then
    echo "already applied: $name"
  elif git -C "$chip" apply --check "$p" 2>/dev/null; then
    git -C "$chip" apply "$p"
    echo "applied:         $name"
  else
    echo "DOES NOT FIT:    $name (connectedhomeip at $(git -C "$chip" rev-parse --short HEAD); made for 99a81bd32)"
    exit 1
  fi
done
