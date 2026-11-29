#!/usr/bin/env bash
# Download a Nasdaq ITCH 5.0 sample day (resumable) and print size + SHA-256
# for data/MANIFEST.md.
#   scripts/download_itch.sh S112825-v50.txt.gz
set -euo pipefail
NAME="$1"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$ROOT/data/raw"
cd "$ROOT/data/raw"
curl -fL --retry 5 -C - -o "$NAME" "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/$NAME"
echo "size_bytes: $(stat -f %z "$NAME" 2>/dev/null || stat -c %s "$NAME")"
echo "sha256: $(shasum -a 256 "$NAME" | cut -d' ' -f1)"
