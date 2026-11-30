#!/usr/bin/env bash
# Full-day cross-check: C++ (raw mmap), C++ (.gz streaming) and Python must
# produce identical digests.
#   scripts/verify_day.sh data/raw/S112825-v50.txt.gz
set -euo pipefail
GZ="$1"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
RAW="${GZ%.gz}.bin"
OUT="${OUT_DIR:-$ROOT/results/raw/$(basename "${GZ%%.*}")}"
mkdir -p "$OUT"
BIN="$ROOT/build/release/itch_stats"

if [[ ! -f "$RAW" ]]; then
  echo "decompressing $GZ -> $RAW"
  gzip -dc "$GZ" > "$RAW.tmp" && mv "$RAW.tmp" "$RAW"
fi

echo "== C++ raw"; "$BIN" "$RAW" --json "$OUT/cpp_raw.json" | tee "$OUT/cpp_raw.txt"
echo "== C++ gz";  "$BIN" "$GZ"  --json "$OUT/cpp_gz.json" > "$OUT/cpp_gz.txt"
echo "== Python";  (time python3 -I "$ROOT/python/lobref/decoder.py" "$RAW" --json "$OUT/py.json") 2>&1 | tee "$OUT/py.txt"

python3 -I "$ROOT/python/lobref/compare.py" "$OUT/cpp_raw.json" "$OUT/py.json" | tee "$OUT/compare_cpp_py.txt"
python3 -I "$ROOT/python/lobref/compare.py" "$OUT/cpp_raw.json" "$OUT/cpp_gz.json" | tee "$OUT/compare_raw_gz.txt"
