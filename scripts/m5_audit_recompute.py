"""M5 audit: recompute the step 5.3 results (validation choice of w and the test-day point estimates)
and the step 5.4 signal set from the saved grids, independently of lobref (only csv and numpy).

    python scripts/m5_audit_recompute.py --grids data/derived --out results/raw/m5-audit/recompute.txt

Definitions are written from research/prereg/EVAL_PLAN.md, not from the lobref code:
  window 09:45:00-15:45:00; grid row t holds the quote after all messages <= t and the OFI over (t-1, t];
  sample t in [09:45:00, 15:45:00 - h]; y = mid(t+h) - mid(t) in ticks; x = OFI over (t-w, t] / D;
  D = time-weighted mean of (qb + qa)/2 over train rows t in (09:45:00, 15:45:00].
"""
import argparse
import csv
import os

import numpy as np

TRAIN = ["S120825", "S120925", "S121025", "S121125", "S121225"]
VAL = "S121625"
TEST = ["S121725", "S121825"]
W0, W1 = 35100, 56700
LOOKBACKS = [1, 5, 10, 30, 60]
HORIZONS = [1, 10, 60]


def load(path):
    rows = {}
    with open(path) as f:
        for r in csv.DictReader(f):
            rows.setdefault(r["symbol"], []).append(r)
    out = {}
    for s, rs in rows.items():
        t = np.array([int(r["t"]) for r in rs])
        bid = np.array([int(r["bid"]) for r in rs], dtype=float)
        ask = np.array([int(r["ask"]) for r in rs], dtype=float)
        valid = (bid > 0) & (ask > 0) & (ask > bid)
        out[s] = {
            "t": t,
            "mid": np.where(valid, (bid + ask) / 200.0, np.nan),
            "spread": np.where(valid, (ask - bid) / 100.0, np.nan),
            "ofi": np.array([int(r["ofi"]) for r in rs], dtype=float),
            "depth_ns": np.array([float(r["depth_ns"]) for r in rs]),
            "valid_ns": np.array([float(r["valid_ns"]) for r in rs]),
        }
    return out


def at(g, t):
    """Index of second t (rows are consecutive seconds)."""
    i = t - g["t"][0]
    assert g["t"][i] == t
    return i


def sample(g, D, h, w):
    ts = np.arange(W0, W1 - h + 1)
    i = ts - g["t"][0]
    assert i[0] - w + 1 >= 0 and i[-1] + h < len(g["mid"])
    ofi_w = np.convolve(g["ofi"], np.ones(w))[i]  # full convolution: entry k = sum of ofi[k-w+1 .. k]
    x = ofi_w / D
    y = g["mid"][i + h] - g["mid"][i]
    ok = ~np.isnan(y)
    return ts, x, y, ok


def ols(x, y):
    X = np.column_stack([np.ones_like(x), x])
    a, b = np.linalg.lstsq(X, y, rcond=None)[0]
    return a, b, y.mean()


def avg_ranks(v):
    order = np.argsort(v, kind="mergesort")
    r = np.empty(len(v))
    sv = v[order]
    i = 0
    while i < len(v):
        j = i
        while j + 1 < len(v) and sv[j + 1] == sv[i]:
            j += 1
        r[order[i:j + 1]] = (i + j) / 2.0 + 1
        i = j + 1
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--grids", default="data/derived")
    ap.add_argument("--signals", nargs="*", default=[])
    ap.add_argument("--w10", type=int, default=1)
    ap.add_argument("--out")
    a = ap.parse_args()
    G = {d: load(os.path.join(a.grids, f"{d}-ofi.csv")) for d in TRAIN + [VAL] + TEST}
    syms = sorted(G[TRAIN[0]])
    lines = []
    D = {}
    for s in syms:
        num = den = 0.0
        for d in TRAIN:
            g = G[d][s]
            m = (g["t"] > W0) & (g["t"] <= W1)
            num += g["depth_ns"][m].sum()
            den += g["valid_ns"][m].sum()
        D[s] = num / den
    lines.append("D: " + " ".join(f"{s}={D[s]:.3f}" for s in syms))

    def fitset(days, s, h, w):
        xs, ys = [], []
        for d in days:
            _, x, y, ok = sample(G[d][s], D[s], h, w)
            xs.append(x[ok]), ys.append(y[ok])
        return ols(np.concatenate(xs), np.concatenate(ys))

    def scoreset(days, models, h, w):
        num = den = 0.0
        yh_all, y_all, hit, elig = [], [], 0, 0
        for s in syms:
            a_, b_, ybar = models[s]
            for d in days:
                _, x, y, ok = sample(G[d][s], D[s], h, w)
                x, y = x[ok], y[ok]
                yh = a_ + b_ * x
                num += ((y - yh) ** 2).sum()
                den += ((y - ybar) ** 2).sum()
                yh_all.append(yh), y_all.append(y)
                e = (y != 0) & (yh != 0)
                elig += int(e.sum())
                hit += int((np.sign(y[e]) == np.sign(yh[e])).sum())
        yh, y = np.concatenate(yh_all), np.concatenate(y_all)
        ic = np.corrcoef(avg_ranks(yh), avg_ranks(y))[0, 1]
        return 1 - num / den, ic, hit / elig, len(y)

    lines.append("validation (fit on train): pooled OOS R2 by (h, w)")
    for h in HORIZONS:
        best = None
        for w in LOOKBACKS:
            models = {s: fitset(TRAIN, s, h, w) for s in syms}
            r2, ic, hr, n = scoreset([VAL], models, h, w)
            lines.append(f"  h={h:>2} w={w:>2} R2={r2:.6f} IC={ic:.4f} hit={hr:.4f} n={n}")
            if best is None or r2 > best[1]:
                best = (w, r2)
        lines.append(f"  -> h={h} chosen w={best[0]}")

    lines.append("test (fit on train + validation, w = 1 at every horizon as in CHOICES.md)")
    models10 = None
    for h in HORIZONS:
        models = {s: fitset(TRAIN + [VAL], s, h, 1) for s in syms}
        if h == 10:
            models10 = models
        r2, ic, hr, n = scoreset(TEST, models, h, 1)
        lines.append(f"  h={h:>2} pooled R2={r2:.6f} IC={ic:.4f} hit={hr:.4f} n={n}")

    # step 5.4 signals: c = per-second-sampled mean spread on train + 0.6 (as implemented),
    # candidates |yhat| > 0.5 c on each test day, compared with the saved signals files
    c = {}
    for s in syms:
        v = np.concatenate([G[d][s]["spread"][(G[d][s]["t"] > W0) & (G[d][s]["t"] <= W1)] for d in TRAIN])
        c[s] = np.nanmean(v) + 0.6
    lines.append("c (per-second sampled spread + 0.6): " + " ".join(f"{s}={c[s]:.5f}" for s in syms))
    for path in a.signals:
        day = [d for d in TEST + [VAL] if d in os.path.basename(path)][0]
        mine = set()
        for s in syms:
            a_, b_, _ = models10[s]
            ts, x, _, _ = sample(G[day][s], D[s], 10, a.w10)
            yh = a_ + b_ * x
            for t, v in zip(ts, yh):
                if abs(v) > 0.5 * c[s]:
                    mine.add((s, int(t), round(float(v), 9)))
        theirs = set()
        with open(path) as f:
            for r in csv.DictReader(f):
                theirs.add((r["symbol"], int(r["t"]), round(float(r["yhat"]), 9)))
        th2 = sum(1 for s, t, v in mine if abs(v) > 2 * c[s])
        lines.append(f"signals {day}: recomputed {len(mine)}, saved {len(theirs)}, equal={mine == theirs}, "
                     f"above theta=2: {th2}")
    text = "\n".join(lines) + "\n"
    print(text, end="")
    if a.out:
        os.makedirs(os.path.dirname(a.out), exist_ok=True)
        open(a.out, "w").write(text)


if __name__ == "__main__":
    main()
