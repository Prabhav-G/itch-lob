"""M5 research computations on the per-second OFI grid (cpp/apps/ofi_grid.cpp).
Definitions follow research/prereg/EVAL_PLAN.md; section numbers refer to it.

    python -m lobref.ofi_research contemporaneous <grid.csv>... --out dir   (5.2, train days)
"""
from __future__ import annotations

import argparse
import csv
import math
import os
import statistics
import sys
from collections import defaultdict

WINDOW = (9 * 3600 + 45 * 60, 15 * 3600 + 45 * 60)  # 09:45:00 .. 15:45:00 Eastern (section 1)
TICK = 100  # $0.01 in ITCH price units


def load_grid(path: str) -> dict[str, dict]:
    """symbol -> {t: list, mid: list (ticks; None if invalid), ofi, depth_ns, valid_ns}, t ascending."""
    out: dict[str, dict] = defaultdict(lambda: {"t": [], "mid": [], "ofi": [], "depth_ns": [], "valid_ns": []})
    for r in csv.DictReader(open(path)):
        g = out[r["symbol"]]
        b, a = int(r["bid"]), int(r["ask"])
        g["t"].append(int(r["t"]))
        g["mid"].append((b + a) / 2 / TICK if b and a and a > b else None)
        g["ofi"].append(int(r["ofi"]))
        g["depth_ns"].append(float(r["depth_ns"]))
        g["valid_ns"].append(int(r["valid_ns"]))
    return dict(out)


def mean_depth(grids: list[dict[str, dict]], window=WINDOW) -> dict[str, float]:
    """D per ticker: time-weighted mean of (qb + qa) / 2 over the window, across days (section 2)."""
    num, den = defaultdict(float), defaultdict(float)
    for g in grids:
        for s, x in g.items():
            for t, d, v in zip(x["t"], x["depth_ns"], x["valid_ns"]):
                if window[0] < t <= window[1]:
                    num[s] += d
                    den[s] += v
    return {s: num[s] / den[s] for s in num if den[s]}


def intervals(x: dict, delta: int, window=WINDOW):
    """Non-overlapping intervals (t0, t0 + delta] inside the window: (OFI sum, mid change in ticks).
    Intervals whose start or end mid is invalid are dropped and counted."""
    idx = {t: i for i, t in enumerate(x["t"])}
    pts, dropped = [], 0
    t0 = window[0]
    while t0 + delta <= window[1]:
        i0, i1 = idx[t0], idx[t0 + delta]
        m0, m1 = x["mid"][i0], x["mid"][i1]
        if m0 is None or m1 is None:
            dropped += 1
        else:
            pts.append((sum(x["ofi"][i0 + 1:i1 + 1]), m1 - m0))
        t0 += delta
    return pts, dropped


def ols(xs: list[float], ys: list[float], nw_lags: int = 5) -> dict:
    """y = a + b x: slope, intercept, R^2, and the slope's Newey-West (Bartlett) HAC t-statistic."""
    n = len(xs)
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    syy = sum((y - my) ** 2 for y in ys)
    b = sxy / sxx
    a = my - b * mx
    u = [y - a - b * x for x, y in zip(xs, ys)]
    r2 = 1 - sum(e * e for e in u) / syy if syy else float("nan")
    z = [(x - mx) * e for x, e in zip(xs, u)]
    s = sum(v * v for v in z)
    for l in range(1, nw_lags + 1):
        w = 1 - l / (nw_lags + 1)
        s += 2 * w * sum(z[i] * z[i - l] for i in range(l, n))
    se = math.sqrt(s) / sxx
    return {"n": n, "alpha": a, "beta": b, "r2": r2, "t_nw": b / se if se else float("nan")}


def contemporaneous(paths: list[str], deltas=(1, 10, 60), window=WINDOW) -> tuple[list[dict], dict]:
    grids = [load_grid(p) for p in paths]
    D = mean_depth(grids, window)
    rows = []
    for p, g in zip(paths, grids):
        day = os.path.basename(p).split("-")[0]
        for s in sorted(g):
            for d in deltas:
                pts, dropped = intervals(g[s], d, window)
                fit = ols([o / D[s] for o, _ in pts], [m for _, m in pts])
                rows.append({"day": day, "symbol": s, "delta_s": d, "dropped": dropped, "depth_D": D[s], **fit})
    return rows, D


def summarise(rows: list[dict], tiers: dict[str, str]) -> tuple[list[dict], dict]:
    by = defaultdict(list)
    for r in rows:
        by[(r["symbol"], r["delta_s"])].append(r)
    out = []
    for (s, d), rs in sorted(by.items(), key=lambda kv: (kv[0][1], kv[0][0])):
        out.append({"symbol": s, "tier": tiers.get(s, "?"), "delta_s": d, "days": len(rs),
                    "median_r2": statistics.median(r["r2"] for r in rs),
                    "median_beta": statistics.median(r["beta"] for r in rs),
                    "min_t_nw": min(r["t_nw"] for r in rs),
                    "beta_positive_days": sum(r["beta"] > 0 for r in rs)})
    ten = [r for r in rows if r["delta_s"] == 10]
    med_of_medians = statistics.median(o["median_r2"] for o in out if o["delta_s"] == 10)
    gate = {"beta_positive": sum(r["beta"] > 0 for r in ten), "ticker_days": len(ten),
            "median_of_ticker_median_r2_10s": med_of_medians,
            "pass": all(r["beta"] > 0 for r in ten) and med_of_medians >= 0.10}
    return out, gate


def write_csv(path: str, rows: list[dict]) -> None:
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]))
        w.writeheader()
        for r in rows:
            w.writerow({k: f"{v:.6g}" if isinstance(v, float) else v for k, v in r.items()})


def main() -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("contemporaneous")
    c.add_argument("grids", nargs="+")
    c.add_argument("--tickers", default=os.path.join(os.path.dirname(__file__), "..", "..", "config",
                                                     "m5_tickers.csv"))
    c.add_argument("--out")
    c.add_argument("--window", default=None, help="first,last second (default 09:45-15:45)")
    a = ap.parse_args()
    tiers = {r["symbol"]: r["tier"] for r in csv.DictReader(open(a.tickers))}
    win = tuple(int(v) for v in a.window.split(",")) if a.window else WINDOW
    rows, D = contemporaneous(a.grids, window=win)
    summ, gate = summarise(rows, tiers)
    lines = [f"days={len(a.grids)} depth D (shares): " + " ".join(f"{s}={v:.1f}" for s, v in sorted(D.items()))]
    lines.append(f"{'symbol':<7}{'tier':<7}{'delta':>6}{'median R2':>11}{'median beta':>13}{'min NW t':>10}"
                 f"{'beta>0 days':>13}")
    for o in summ:
        lines.append(f"{o['symbol']:<7}{o['tier']:<7}{o['delta_s']:>5}s{o['median_r2']:11.3f}{o['median_beta']:13.3f}"
                     f"{o['min_t_nw']:10.1f}{o['beta_positive_days']:>8}/{o['days']}")
    lines.append(f"GATE (10 s): beta>0 in {gate['beta_positive']}/{gate['ticker_days']} ticker-days; median of "
                 f"ticker median R2 = {gate['median_of_ticker_median_r2_10s']:.3f} (need >= 0.10) -> "
                 f"{'PASS' if gate['pass'] else 'FAIL'}")
    text = "\n".join(lines) + "\n"
    print(text, end="")
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        write_csv(os.path.join(a.out, "contemporaneous_ticker_days.csv"), rows)
        write_csv(os.path.join(a.out, "contemporaneous_summary.csv"), summ)
        open(os.path.join(a.out, "contemporaneous.txt"), "w").write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
