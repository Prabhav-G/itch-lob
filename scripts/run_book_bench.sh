#!/usr/bin/env bash
# Order book ablation benchmarks: throughput (N runs) and per-message latency
# (1 run) for each implementation, on the uncompressed day file.
#   scripts/run_book_bench.sh data/raw/S112825-v50.txt.bin [runs]
set -euo pipefail
RAW="$1"; RUNS="${2:-5}"
ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
OUT="${OUT_DIR:-$ROOT/results/raw/book-bench-$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$OUT"
BIN="$ROOT/build/release/book_bench"
{
  echo "commit: $(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo none)"
  echo "source_sha256: $(cd "$ROOT" && find cpp CMakeLists.txt CMakePresets.json -type f | sort | xargs shasum -a 256 | shasum -a 256 | cut -d' ' -f1)"
  echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "power: $(pmset -g batt | head -1)"
  echo "lowpowermode: $(pmset -g | awk '/lowpowermode/{print $2}')"
  echo "compiler: $(clang++ --version | head -1)"
  echo "flags: $(grep -o '"command": "[^"]*book_bench.cpp' "$ROOT/build/release/compile_commands.json" | grep -oE ' -O[0-9]| -mcpu=[a-z0-9]+| -march=[a-z0-9-]+| -DNDEBUG| -std=[a-z0-9+]+' | tr -d '\n')"
} > "$OUT/env.txt"
cat "$OUT/env.txt"
# MODES="throughput latency" (default) or a subset, e.g. MODES=latency
for mode in ${MODES:-throughput latency}; do
  for impl in std pool open vec; do
    n="$RUNS"; [[ "$mode" == latency ]] && n=1
    echo "== $mode $impl"; "$BIN" "$mode" "$impl" "$RAW" "$n" | tee "$OUT/${mode}_$impl.txt"
  done
done
echo "raw output in $OUT"
