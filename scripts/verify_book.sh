#!/usr/bin/env bash
# M3 full-day order book differential: C++ (std and vec books) vs the
# independent Python reference book, per-symbol top-5 hash chains.
#   scripts/verify_book.sh data/raw/S112825-v50.txt.bin [workers]
set -euo pipefail
RAW="$1"; W="${2:-8}"
ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
OUT="${OUT_DIR:-$ROOT/results/raw/m3-$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$OUT"
{
  echo "commit: $(git -C "$ROOT" rev-parse HEAD)"
  echo "uncommitted tracked changes: $(git -C "$ROOT" status --porcelain --untracked-files=no | wc -l | tr -d ' ')"
  echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "power: $(pmset -g batt 2>/dev/null | head -1)"
} | tee "$OUT/env.txt"
for impl in std vec; do
  echo "== C++ $impl"
  ( time "$ROOT/build/release/book_topn" "$RAW" --json "$OUT/cpp_$impl.json" --impl "$impl" ) 2>&1 | tee "$OUT/cpp_$impl.txt"
done
echo "== Python reference ($W workers)"
( time python3 -I "$ROOT/python/lobref/ref_book.py" "$RAW" --json "$OUT/py.json" --workers "$W" ) 2>&1 | tee "$OUT/py.txt"
echo "== compare"
for impl in std vec; do
  python3 -I - "$OUT/cpp_$impl.json" "$OUT/py.json" "$impl" <<'PY' | tee -a "$OUT/compare.txt"
import json, sys
a, b = (json.load(open(f)) for f in sys.argv[1:3])
la, lb = a["by_locate"], b["by_locate"]
diff = sorted(k for k in set(la) | set(lb) if la.get(k) != lb.get(k))
top = {k: a[k] == b[k] for k in ("messages", "updates", "live_end", "anomalies")}
ok = not diff and all(top.values())
print(f"C++ {sys.argv[3]} vs Python: {'MATCH' if ok else 'MISMATCH'} | symbols={len(la)} vs {len(lb)} "
      f"differing_symbols={len(diff)} updates={a['updates']} vs {b['updates']} | fields equal: {top}")
for k in diff[:10]:
    print(f"  locate {k}: cpp={la.get(k)} py={lb.get(k)}")
PY
done
