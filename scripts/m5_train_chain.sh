#!/bin/bash
# Fetch, filter and grid the 5 M5 train days one after another (unattended).
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p results/raw/m5-data
for d in S120825 S120925 S121025 S121125 S121225; do
  if [ -f "results/raw/m5-data/$d/ofi_crosscheck.txt" ] && grep -q "mismatches=0" "results/raw/m5-data/$d/ofi_crosscheck.txt"; then
    echo "$d already done"; continue
  fi
  echo "=== $d $(date +%T)"
  scripts/filter_day.sh "$d-v50.txt.gz"
done
echo "ALL TRAIN DAYS DONE $(date +%T)"
