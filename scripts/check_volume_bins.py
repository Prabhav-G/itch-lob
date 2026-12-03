"""Independent check of volume_curve's per-minute bins (M4d VWAP): re-count executed shares
(E, C executions and P trades; Q crosses excluded) per symbol and 1-minute bin from 09:30 to 16:00
directly from the ITCH framing (2-byte big-endian length + message), with no shared code.

    python scripts/check_volume_bins.py <bins.csv> [--curve curve.csv] <day.bin> [<day.bin> ...]

With --curve, also recomputes the curve from the saved bins (each day's bins / that day's total,
equal-weight mean over days, cumulative) and compares it with curve.csv (max abs difference <= 1e-12).
Exits nonzero if any (day, symbol, bin) count differs or the curve differs.
"""
import csv
import mmap
import os
import sys

T0 = 34200 * 10**9
BIN = 60 * 10**9


def count(path, symbols):
    loc2sym = {}
    bins = {}
    with open(path, "rb") as f:
        mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        n, pos = len(mm), 0
        while pos < n:
            ln = (mm[pos] << 8) | mm[pos + 1]
            p = pos + 2
            t = mm[p]
            if t in (0x45, 0x43, 0x50, 0x52):  # E C P R
                loc = int.from_bytes(mm[p + 1:p + 3], "big")
                if t == 0x52:
                    s = mm[p + 11:p + 19].decode().rstrip()
                    if s in symbols and loc not in loc2sym:
                        loc2sym[loc] = s
                elif loc in loc2sym:
                    ts = int.from_bytes(mm[p + 5:p + 11], "big")
                    if ts >= T0:
                        b = (ts - T0) // BIN
                        if b < 390:
                            q = int.from_bytes(mm[p + 20:p + 24], "big") if t == 0x50 else \
                                int.from_bytes(mm[p + 19:p + 23], "big")
                            key = (loc2sym[loc], b)
                            bins[key] = bins.get(key, 0) + q
            pos = p + ln
    return bins


def check_curve(saved, path):
    days = sorted({d for d, _, _ in saved})
    syms = sorted({s for _, s, _ in saved})
    mine = {}
    for s in syms:
        frac = [0.0] * 390
        for d in days:
            tot = sum(saved[(d, s, k)] for k in range(390))
            for k in range(390):
                frac[k] += saved[(d, s, k)] / tot / len(days)
        cum, acc = [0.0], 0.0
        for v in frac:
            acc += v
            cum.append(acc)
        mine[s] = [c / cum[-1] for c in cum]
    worst, rows = 0.0, 0
    with open(path) as f:
        for r in csv.DictReader(f):
            assert int(r["t0_ns"]) == T0 and int(r["bin_ns"]) == BIN
            worst = max(worst, abs(float(r["cum"]) - mine[r["symbol"]][int(r["k"])]))
            rows += 1
    ok = rows == 391 * len(syms) and worst <= 1e-12
    print(f"curve {os.path.basename(path)}: rows={rows} max_abs_diff={worst:.3g} {'OK' if ok else 'DIFFERS'}")
    return 0 if ok else 1


def main():
    args = sys.argv[1:]
    curve = None
    if "--curve" in args:
        i = args.index("--curve")
        curve = args[i + 1]
        del args[i:i + 2]
    saved = {}
    with open(args[0]) as f:
        for r in csv.DictReader(f):
            saved[(r["day"], r["symbol"], int(r["k"]))] = int(r["shares"])
    symbols = {s for _, s, _ in saved}
    bad = 0
    if curve:
        bad += check_curve(saved, curve)
    for path in args[1:]:
        day = os.path.basename(path)
        mine = count(path, symbols)
        keys = {(s, k) for d, s, k in saved if d == day}
        assert keys, f"no saved bins for {day}"
        diff = sum(1 for (s, k) in keys if mine.get((s, k), 0) != saved[(day, s, k)])
        extra = sum(1 for key in mine if key not in keys)
        tot = sum(mine.values())
        print(f"{day}: bins compared={len(keys)} differ={diff} extra={extra} shares={tot}", flush=True)
        bad += diff + extra
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
