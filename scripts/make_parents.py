#!/usr/bin/env python3
"""Draw a fixed, seeded set of parent orders for the execution-algorithm runs.

Every algorithm is run on the SAME parents, so comparisons are paired. The set
is drawn once and saved (config/parents_dev_s<seed>.csv is committed).

    scripts/make_parents.py --seed 1 --n 100 > config/parents_dev_s1.csv
    scripts/make_parents.py --seed 1 --n 100 --symbols SPY,NVDA,IWM,QQQ,GOOGL,AAPL,TSLA,META,AVGO \
        --last-start 15:20 > config/parents_S121225_s1.csv     (full day, the 9 M5 tickers; VWAP run)

Draws (all uniform unless noted):
  symbol    one of SYMBOLS (liquid Nasdaq-traded names)
  side      buy or sell, 50/50
  qty       log-uniform in [200, 5000] shares, rounded to 100
  duration  5, 10 or 20 minutes
  start     in [09:45, last start] ET, by default 12:20 so every window (plus a 5 s cleanup
            margin) ends before 12:45; the dev day (2025-11-28) is a half day closing at 13:00.
            On a full day --last-start 15:20 keeps every window before 15:41
Parents in the same symbol never overlap (rejection sampling, with a 5 s gap
for the deadline cleanup). Times are ns since midnight ET, the ITCH clock.
Sizes are not scaled to each symbol's volume; doing that from the same day
would use information not available before the trade.
"""
import argparse
import math
import random
import sys

SYMBOLS = ["AAPL", "MSFT", "NVDA", "AMD", "INTC", "QQQ", "TSLA", "AMZN", "META", "GOOGL"]
NS = 1_000_000_000
T0 = (9 * 3600 + 45 * 60) * NS
GAP = 5 * NS


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=100)
    ap.add_argument("--symbols", default=",".join(SYMBOLS))
    ap.add_argument("--last-start", default="12:20", help="HH:MM, latest window start")
    a = ap.parse_args()
    symbols = a.symbols.split(",")
    hh, mm = (int(x) for x in a.last_start.split(":"))
    last_start = (hh * 3600 + mm * 60) * NS
    rng = random.Random(a.seed)
    taken: dict[str, list[tuple[int, int]]] = {s: [] for s in symbols}
    rows = []
    tries = 0
    while len(rows) < a.n:
        tries += 1
        if tries > 100_000:
            print("could not place all parents without overlap", file=sys.stderr)
            return 1
        sym = rng.choice(symbols)
        side = rng.choice("BS")
        qty = int(round(math.exp(rng.uniform(math.log(200), math.log(5000))) / 100.0)) * 100
        dur = rng.choice([5, 10, 20]) * 60 * NS
        start = T0 + rng.randrange((last_start - T0) // NS) * NS
        end = start + dur
        if any(start < e + GAP and s < end + GAP for s, e in taken[sym]):
            continue
        taken[sym].append((start, end))
        rows.append((sym, side, qty, start, end))
    rows.sort(key=lambda r: (r[3], r[0]))
    print("id,symbol,side,qty,start_ns,end_ns")
    for i, (sym, side, qty, start, end) in enumerate(rows, 1):
        print(f"{i},{sym},{side},{qty},{start},{end}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
