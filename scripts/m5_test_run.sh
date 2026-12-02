#!/bin/bash
# M5: the single run on the test days (research/prereg/EVAL_PLAN.md sections 4 and 5).
# Reads w and theta from research/prereg/CHOICES.md, refits on train + validation,
# and runs:
#   5.3  python -m lobref.ofi_predict test (B = 2000, seed 1)
#   5.4  both strategies x 3 fill models x {0, 1 ms} latency on both test days,
#        then the P&L analysis per configuration (with the audit-log and quote checks)
# Refuses to run if the output directory already exists: the test days are used once.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${M5_OUT:-results/raw/m5-test}  # override only to rehearse the script on non-test days
case "$OUT" in /*) ;; *) OUT="$PWD/$OUT" ;; esac
[ -e "$OUT" ] && { echo "$OUT exists: the test run has already happened" >&2; exit 1; }
TRAIN="S120825 S120925 S121025 S121125 S121225"; VAL=S121625; TEST=${M5_TEST:-"S121725 S121825"}
g() { for d in "$@"; do printf '../data/derived/%s-ofi.csv ' "$d"; done; }
W=$(sed -n 's/^w_by_h:.*10=\([0-9]*\).*/\1/p' research/prereg/CHOICES.md)
THETA=$(sed -n 's/^theta: *//p' research/prereg/CHOICES.md)
[ -n "$W" ] && [ -n "$THETA" ] || { echo "CHOICES.md must give w and theta" >&2; exit 1; }
for d in $TEST; do
  grep -q "mismatches=0" results/raw/m5-data/$d/ofi_crosscheck.txt || { echo "$d not verified" >&2; exit 1; }
done
mkdir -p $OUT/predict $OUT/strategy
git rev-parse HEAD > $OUT/commit.txt
echo "w(h=10)=$W theta=$THETA started $(date -u +%FT%TZ)" | tee $OUT/choices_used.txt

# ---- 5.3 ----
(cd python && uv run python -m lobref.ofi_predict test --train $(g $TRAIN) --val $(g $VAL) --test $(g $TEST) \
   --choices ../research/prereg/CHOICES.md --boot 2000 --seed 1 --out "$OUT/predict")

# ---- 5.4 ----
for d in $TEST; do
  (cd python && uv run python -m lobref.ofi_strategy signals --train $(g $TRAIN) --val ../data/derived/$VAL-ofi.csv \
     --day ../data/derived/$d-ofi.csv --w "$W" --out $OUT/strategy/signals_$d.csv)
done
for ex in aggressive passive; do
  for m in queue tradethrough touch; do
    for lat in 0 1000000; do
      cfg=${ex}_${m}_lat$((lat / 1000000))
      for d in $TEST; do
        build/release/ofi_trade data/derived/$d-m5.bin --signals $OUT/strategy/signals_$d.csv --theta "$THETA" \
          --exit $ex --model $m --lat-in $lat --lat-md $lat --trades $OUT/strategy/trades_${cfg}_$d.csv \
          --audit $OUT/strategy/audit_${cfg}_$d.bin > $OUT/strategy/run_${cfg}_$d.txt
      done
      (cd python && uv run python -m lobref.ofi_strategy pnl $(for d in $TEST; do printf '%s ' $OUT/strategy/trades_${cfg}_$d.csv; done) \
         --grids $(g $TEST) --audits $(for d in $TEST; do printf '%s ' $OUT/strategy/audit_${cfg}_$d.bin; done) \
         --boot 2000 --seed 1 --out $OUT/strategy/pnl_$cfg.txt) > /dev/null
      echo "$cfg: $(sed -n 2,3p $OUT/strategy/pnl_$cfg.txt | tr '\n' ' ')"
    done
  done
done | tee $OUT/strategy/summary.txt
echo "finished $(date -u +%FT%TZ)" >> $OUT/choices_used.txt
