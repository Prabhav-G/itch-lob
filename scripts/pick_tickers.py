#!/usr/bin/env python3
"""Pick the M5 research tickers from the dev day's per-stock stats
(cpp/apps/ticker_stats.cpp). The dev day (2025-11-28) is not a research day,
so choosing on it doesn't look at any train, validation or test data.

Rule, fixed before looking at research data:
  1. Rank symbols by regular-hours executed notional (most liquid first).
  2. One share class per issuer: drop GOOG when GOOGL ranks higher (and vice versa).
  3. Tiers by the time-weighted spread:
       large-tick: one_tick_frac >= 0.80  (spread is one cent at least 80% of the time)
       small-tick: spread_ticks >= 4
       mid-tick:   everything else
  4. Take the 3 most liquid symbols in each tier: 9 tickers.

    scripts/pick_tickers.py results/raw/m5-tickers/dev_day_ticker_stats.csv > config/m5_tickers.csv
"""
import csv
import sys

SAME_ISSUER = [{"GOOG", "GOOGL"}]
PER_TIER = 3


def tier(r):
    if float(r["one_tick_frac"]) >= 0.80:
        return "large"
    if float(r["spread_ticks"]) >= 4:
        return "small"
    return "mid"


def main(path):
    rows = [r for r in csv.DictReader(open(path)) if r["spread_ticks"] not in ("nan", "")]
    rows.sort(key=lambda r: -float(r["notional_usd"]))
    taken, seen_issuers = {"large": [], "mid": [], "small": []}, set()
    for r in rows:
        group = next((frozenset(g) for g in SAME_ISSUER if r["symbol"] in g), None)
        if group is not None:
            if group in seen_issuers:
                continue
            seen_issuers.add(group)
        t = tier(r)
        if len(taken[t]) < PER_TIER:
            taken[t].append(r)
        if all(len(v) == PER_TIER for v in taken.values()):
            break
    w = csv.writer(sys.stdout)
    w.writerow(["symbol", "tier", "notional_usd", "spread_ticks", "one_tick_frac", "mid_usd", "messages"])
    for t in ("large", "mid", "small"):
        for r in taken[t]:
            w.writerow([r["symbol"], t, r["notional_usd"], r["spread_ticks"], r["one_tick_frac"], r["mid_usd"],
                        r["messages"]])


if __name__ == "__main__":
    main(sys.argv[1])
