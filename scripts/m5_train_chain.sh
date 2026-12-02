#!/bin/bash
# Fetch, filter and grid the 5 M5 train days one after another (unattended).
# Day 1 may already be downloading via scripts/download_itch.sh: wait for it,
# then record its size and hash the same way that script does.
set -euo pipefail
cd "$(dirname "$0")/.."
while pgrep -f "curl.*S120825-v50.txt.gz" > /dev/null; do sleep 30; done
mkdir -p results/raw/m5-data/S120825
if [ -f data/raw/S120825-v50.txt.gz ] && [ ! -f results/raw/m5-data/S120825/download.txt ]; then
  { echo "size_bytes: $(stat -f %z data/raw/S120825-v50.txt.gz)";
    echo "sha256: $(shasum -a 256 data/raw/S120825-v50.txt.gz | cut -d' ' -f1)"; } > results/raw/m5-data/S120825/download.txt
fi
for d in S120825 S120925 S121025 S121125 S121225; do
  if [ -f "results/raw/m5-data/$d/ofi_crosscheck.txt" ] && grep -q "mismatches=0" "results/raw/m5-data/$d/ofi_crosscheck.txt"; then
    echo "$d already done"; continue
  fi
  echo "=== $d $(date +%T)"
  scripts/filter_day.sh "$d-v50.txt.gz"
done
echo "ALL TRAIN DAYS DONE $(date +%T)"
