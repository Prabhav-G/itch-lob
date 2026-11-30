#!/usr/bin/env bash
# Run all parser benchmarks and save raw output.
#   scripts/run_bench.sh data/raw/S112825-v50.txt.gz [runs]
set -euo pipefail
GZ="$1"; RUNS="${2:-10}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
RAW="${GZ%.gz}.bin"
STAMP="$(date +%Y%m%d-%H%M%S)"
OUT="${OUT_DIR:-$ROOT/results/raw/bench-$STAMP}"
mkdir -p "$OUT"
BIN="$ROOT/build/release/itch_bench"

{
  echo "commit: $(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo none)"
  echo "dirty: $(git -C "$ROOT" status --porcelain 2>/dev/null | grep -v '^??' | wc -l | tr -d ' ') tracked files modified"
  echo "source_sha256: $(cd "$ROOT" && find cpp CMakeLists.txt CMakePresets.json -type f | sort | xargs shasum -a 256 | shasum -a 256 | cut -d' ' -f1)"
  echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "power: $(pmset -g batt | head -1)"
  echo "lowpowermode: $(pmset -g | awk '/lowpowermode/{print $2}')"
  echo "compiler: $(clang++ --version | head -1)"
  grep -E "CMAKE_BUILD_TYPE|CMAKE_CXX_FLAGS_RELEASE" "$ROOT/build/release/CMakeCache.txt"
} > "$OUT/env.txt"
cat "$OUT/env.txt"

for mode in framing decode mmap_decode; do
  echo "== $mode"; "$BIN" "$mode" "$RAW" "$RUNS" | tee "$OUT/$mode.txt"
done
echo "== gz"; "$BIN" gz "$GZ" "$RUNS" | tee "$OUT/gz.txt"
echo "raw output in $OUT"
