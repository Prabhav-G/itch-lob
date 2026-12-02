#!/bin/bash
# One research day, end to end, keeping disk use low (PLAN storage policy):
#   download (resumable) -> size + SHA-256 -> filter to the M5 tickers ->
#   verify the filtered books -> delete the .gz.
#
#   scripts/filter_day.sh S120825-v50.txt.gz [--keep]
#
# Verification: book_topn's per-symbol top-of-book hash chain over the FULL
# day must equal the chain over the filtered file for every chosen symbol, the
# filtered file must parse cleanly and end with End of Messages, and every
# chosen symbol must be present. Only then is the .gz deleted (unless --keep).
# Writes results/raw/m5-data/<day>/ (logs, chains) and appends to
# results/raw/m5-data/manifest.csv (raw and filtered sizes and hashes).
set -euo pipefail
cd "$(dirname "$0")/.."
NAME=$1
KEEP=${2:-}
DAY=${NAME%%-*}
RAW=data/raw/$NAME
OUT=data/derived/$DAY-m5.bin
LOG=results/raw/m5-data/$DAY
mkdir -p "$LOG" data/derived
SYMS=$(tail -n +2 config/m5_tickers.csv | cut -d, -f1 | paste -sd, -)
for b in itch_filter book_topn itch_stats ofi_grid; do
  [ -x build/release/$b ] || { echo "build first: cmake --build --preset release" >&2; exit 1; }
done

[ -f "$RAW" ] && [ -f "$LOG/download.txt" ] || scripts/download_itch.sh "$NAME" | tee "$LOG/download.txt"
# the server's size must match what we have (a cut-off download can't pass)
SERVER=$(curl -sIL "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/$NAME" | grep -i '^content-length' | tail -1 | tr -d '\r' | awk '{print $2}')
HAVE=$(stat -f %z "$RAW")
echo "server_size=$SERVER local_size=$HAVE" | tee "$LOG/size_check.txt"
[ "$SERVER" = "$HAVE" ] || { echo "size mismatch" >&2; exit 1; }
build/release/itch_filter "$RAW" --symbols "$SYMS" --out "$OUT" | tee "$LOG/filter.txt"
build/release/itch_stats "$OUT" > "$LOG/filtered_stats.txt"
grep -q "status: 0" "$LOG/filtered_stats.txt"
grep -q "ends with End of Messages (S/C): yes" "$LOG/filtered_stats.txt"
build/release/book_topn "$RAW" --json "$LOG/full_topn.json" --impl vec > "$LOG/full_topn.txt"
build/release/book_topn "$OUT" --json "$LOG/filtered_topn.json" --impl vec > "$LOG/filtered_topn.txt"
python3 - "$LOG" <<'EOF' | tee "$LOG/verify.txt"
import json, sys
log = sys.argv[1]
full = json.load(open(f"{log}/full_topn.json"))
filt = json.load(open(f"{log}/filtered_topn.json"))
locs = filt["by_locate"]
bad = [k for k, v in locs.items() if full["by_locate"].get(k) != v]
anom = sum(int(v) for v in filt["anomalies"].values())
print(f"symbols={len(locs)} chains_equal={len(locs) - len(bad)} differ={bad} filtered_anomalies={anom}")
sys.exit(1 if bad or anom or len(locs) != 9 else 0)
EOF
SIZE=$(grep size_bytes "$LOG/download.txt" | awk '{print $2}')
SHA=$(grep sha256 "$LOG/download.txt" | awk '{print $2}')
FSHA=$(shasum -a 256 "$OUT" | cut -d' ' -f1)
FSIZE=$(stat -f %z "$OUT")
M=results/raw/m5-data/manifest.csv
[ -f $M ] || echo "file,size_bytes,sha256,filtered_file,filtered_size_bytes,filtered_sha256,symbols,date_utc" > $M
echo "$NAME,$SIZE,$SHA,$(basename "$OUT"),$FSIZE,$FSHA,$SYMS,$(date -u +%FT%TZ)" >> $M
rm -f "$LOG/full_topn.json"  # large; the filtered symbols' chains are in filtered_topn.json and matched
if [ "$KEEP" != "--keep" ]; then rm -f "$RAW"; echo "deleted $RAW"; fi
# per-second quotes and OFI (C++), checked row by row against the Python reference
build/release/ofi_grid "$OUT" --symbols "$SYMS" --csv "data/derived/$DAY-ofi.csv" | tee "$LOG/ofi_grid.txt"
(cd python && uv run python -m lobref.ofi_ref "../$OUT" "../data/derived/$DAY-ofi.csv" --symbols "$SYMS") | tee "$LOG/ofi_crosscheck.txt"
grep -q "mismatches=0" "$LOG/ofi_crosscheck.txt"
echo "DONE $DAY"
