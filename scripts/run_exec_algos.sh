#!/bin/bash
# Run every execution algorithm on the saved parent set under every fill model
# and two latency settings (M4d), plus a determinism rerun of each algorithm.
#
#   scripts/run_exec_algos.sh [itch file] [parents csv]
#
# Defaults: the dev day and config/parents_dev_s1.csv. Algorithm parameters
# are the exec_run defaults (TWAP 20 slices; POV 10%, 1 s checks; PA urgency
# 0.5, drift 10 bps, 1 s checks; aggressive children up to 5 bps through the
# touch; deadline cleanup 10 x 100 ms, up to 20 bps). Latency settings: 0 and
# 1 ms each way. Runs 3 at a time (each ~0.65 GB, ~70-80 s).
# Output: results/raw/m4d-<UTC timestamp>/ with each run's summary, results
# CSV and gzipped audit log, plus env.txt and determinism.txt.
set -euo pipefail
cd "$(dirname "$0")/.."
FILE=${1:-data/raw/S112825-v50.txt.gz}
PARENTS=${2:-config/parents_dev_s1.csv}
BIN=build/release/exec_run
[ -x "$BIN" ] || { echo "build first: cmake --preset release && cmake --build --preset release" >&2; exit 1; }
OUT=results/raw/m4d-$(date -u +%Y%m%d-%H%M%S)
mkdir -p "$OUT"
{
  echo "commit: $(git rev-parse HEAD)"
  echo "uncommitted tracked changes: $(git status --porcelain -uno | wc -l | tr -d ' ')"
  echo "date: $(date -u +%FT%TZ)"
  echo "power: $(pmset -g batt 2>/dev/null | head -1 || echo unknown)"
  echo "file: $FILE"
  echo "parents: $PARENTS sha256 $(shasum -a 256 "$PARENTS" | cut -d' ' -f1)"
} > "$OUT/env.txt"

run() {  # name algo model lat
  local name=$1 algo=$2 model=$3 lat=$4
  "$BIN" "$FILE" --parents "$PARENTS" --algo "$algo" --model "$model" --lat-in "$lat" --lat-md "$lat" \
    --audit "$OUT/$name.audit.bin" --results "$OUT/$name.csv" > "$OUT/$name.txt" 2>&1
}

jobs=()
for algo in twap pov pa; do
  for model in queue tradethrough touch; do
    for lat in 0 1000000; do
      jobs+=("${algo}_${model}_lat${lat} $algo $model $lat")
    done
  done
  jobs+=("${algo}_queue_lat0_rerun $algo queue 0")
done
i=0
for j in "${jobs[@]}"; do
  run $j &
  i=$((i + 1))
  if (( i % 3 == 0 )); then wait; fi
done
wait

{
  for algo in twap pov pa; do
    a="$OUT/${algo}_queue_lat0" b="$OUT/${algo}_queue_lat0_rerun"
    if cmp -s "$a.audit.bin" "$b.audit.bin" && cmp -s "$a.csv" "$b.csv" &&
       diff -q <(grep -v wall_s "$a.txt") <(grep -v wall_s "$b.txt") > /dev/null; then
      echo "$algo: rerun IDENTICAL (audit log, results csv, summary except wall time)"
    else
      echo "$algo: rerun DIFFERS"
    fi
  done
} > "$OUT/determinism.txt"
rm -f "$OUT"/*_rerun.audit.bin
gzip -9 "$OUT"/*.audit.bin
echo "power at end: $(pmset -g batt 2>/dev/null | head -1 || echo unknown)" >> "$OUT/env.txt"
cat "$OUT/determinism.txt"
echo "DONE $OUT"
