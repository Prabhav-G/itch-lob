#!/usr/bin/env bash
# Download a Nasdaq ITCH 5.0 day file and print size + SHA-256 for the manifest.
#   scripts/download_itch.sh S112825-v50.txt.gz [segments]
#
# The server limits the speed of each connection (measured 2026-12-01: one
# connection fell to ~0.45 MB/s while a second one got ~4.7 MB/s), so the file
# is fetched as N byte ranges in parallel (default 8), each resumable and
# retried, then joined. The joined size must equal the server's
# Content-Length; gzip integrity (CRC) is checked later by every reader of the file
# (itch_filter fails on any gzip stream error).
set -euo pipefail
NAME="$1"
SEG="${2:-8}"
URL="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/$NAME"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$ROOT/data/raw"
cd "$ROOT/data/raw"
SIZE=$(curl -sIL "$URL" | grep -i '^content-length' | tail -1 | tr -d '\r' | awk '{print $2}')
[ -n "$SIZE" ] || { echo "no Content-Length for $URL" >&2; exit 1; }
if [ -f "$NAME" ] && [ "$(stat -f %z "$NAME" 2>/dev/null || stat -c %s "$NAME")" = "$SIZE" ]; then
  echo "already complete" >&2
else
  PART=$(( (SIZE + SEG - 1) / SEG ))
  pids=()
  for i in $(seq 0 $((SEG - 1))); do
    a=$(( i * PART )); b=$(( a + PART - 1 )); [ $b -ge $SIZE ] && b=$((SIZE - 1))
    want=$(( b - a + 1 ))
    (
      f="$NAME.part$i"
      # No curl --retry: curl restarts a range from its start on retry and,
      # writing to stdout, cannot discard what it already appended. Each try
      # here resumes from the bytes actually on disk instead. A transfer below
      # 10 KB/s for 2 minutes (e.g. a connection dead after sleep) is aborted and resumed.
      # Give up only after 40 consecutive tries that add no bytes (15 s apart,
      # about 10 minutes without progress, e.g. no network after a sleep).
      stuck=0; last=-1
      while [ $stuck -lt 40 ]; do
        have=$( [ -f "$f" ] && (stat -f %z "$f" 2>/dev/null || stat -c %s "$f") || echo 0)
        [ "$have" -ge "$want" ] && break
        if [ "$have" -gt "$last" ]; then stuck=0; else stuck=$((stuck + 1)); fi
        last=$have
        curl -sf --connect-timeout 30 --speed-limit 10240 --speed-time 120 -r "$((a + have))-$b" "$URL" >> "$f" || sleep 15
      done
      have=$(stat -f %z "$f" 2>/dev/null || stat -c %s "$f")
      [ "$have" -eq "$want" ] || { echo "segment $i incomplete: $have of $want" >&2; exit 1; }
    ) &
    pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p"; done
  for i in $(seq 0 $((SEG - 1))); do
    h=$(stat -f %z "$NAME.part$i" 2>/dev/null || stat -c %s "$NAME.part$i")
    a=$(( i * PART )); b=$(( a + PART - 1 )); [ $b -ge $SIZE ] && b=$((SIZE - 1))
    [ "$h" -eq $(( b - a + 1 )) ] || { echo "segment $i has $h bytes, expected $(( b - a + 1 ))" >&2; exit 1; }
  done
  : > "$NAME.tmp"
  for i in $(seq 0 $((SEG - 1))); do cat "$NAME.part$i" >> "$NAME.tmp" && rm "$NAME.part$i"; done
  mv "$NAME.tmp" "$NAME"
fi
GOT=$(stat -f %z "$NAME" 2>/dev/null || stat -c %s "$NAME")
[ "$GOT" = "$SIZE" ] || { echo "size $GOT != server $SIZE" >&2; exit 1; }
echo "size_bytes: $GOT"
echo "sha256: $(shasum -a 256 "$NAME" | cut -d' ' -f1)"
