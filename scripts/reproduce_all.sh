#!/usr/bin/env bash
# Reproduce every logged result from a clean build of the committed code, into
# one new folder results/raw/run-<timestamp>/. Correctness first, then timing.
#   scripts/reproduce_all.sh data/raw/S112825-v50.txt.gz
set -euo pipefail
GZ="$1"
ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
cd "$ROOT"
RAW="${GZ%.gz}.bin"
RUN="$ROOT/results/raw/run-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RUN"
{
  echo "commit: $(git rev-parse HEAD)"
  echo "uncommitted tracked changes: $(git status --porcelain --untracked-files=no | wc -l | tr -d ' ')"
  echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "power: $(pmset -g batt | head -1)"
} | tee "$RUN/env.txt"

echo "### clean release build"
rm -rf build/release
cmake --preset release > "$RUN/build.log" 2>&1
cmake --build --preset release -j 8 >> "$RUN/build.log" 2>&1

echo "### 1. parser full-day cross-check (C++ mmap, C++ gz, Python)"
OUT_DIR="$RUN/verify" scripts/verify_day.sh "$GZ"

echo "### 2. order book replay with crossed-book attribution"
mkdir -p "$RUN/book"
build/release/book_replay "$GZ" | tee "$RUN/book/book_replay_std.txt"

echo "### 3. all book implementations: top-of-book digest + mid-day invariant checks"
for impl in std pool open vec; do
  echo "== $impl"; build/release/book_bench digest "$impl" "$RAW" | tee "$RUN/book/digest_$impl.txt"
done

echo "### 4. parser benchmarks"
OUT_DIR="$RUN/parser-bench" scripts/run_bench.sh "$GZ" 10

echo "### 5. order book benchmarks"
OUT_DIR="$RUN/book-bench" scripts/run_book_bench.sh "$RAW" 5
echo "### 6. matching engine benchmarks"
mkdir -p "$RUN/match-bench"
build/release/match_bench throughput 10000000 10 1 | tee "$RUN/match-bench/throughput.txt"
build/release/match_bench latency 10000000 1 1 | tee "$RUN/match-bench/latency.txt"
echo "### 7. execution algorithms (M4d; ~10 min, writes its own results/raw/m4d-* directory)"
scripts/run_exec_algos.sh "$GZ" | tee "$RUN/exec-algos.txt"
echo "### 8. transaction cost analysis of those runs (M4e)"
M4D=$(tail -1 "$RUN/exec-algos.txt" | sed 's/^DONE //')
(cd python && uv run python -m lobref.tca "../$M4D" --out "../$M4D/tca") | tee "$RUN/tca.txt"
echo "### done: $RUN"
