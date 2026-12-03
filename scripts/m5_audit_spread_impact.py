"""M5 audit: does using the exact time-weighted spread (ofi_grid --spread) instead of the per-second
sampled spread in the cost c change any step 5.4 decision? Counts |yhat| > theta*c for every theta on
the validation day (model fit on train, as for the theta choice) and the test days (fit on train + val).

    python scripts/m5_audit_spread_impact.py   (from the repo root, after m5_audit_recompute.py's inputs exist)
"""
import csv
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(__file__))
import m5_audit_recompute as R  # noqa: E402

THETAS = [0.5, 1.0, 1.5, 2.0]
G = {d: R.load(f"data/derived/{d}-ofi.csv") for d in R.TRAIN + [R.VAL] + R.TEST}
syms = sorted(G[R.TRAIN[0]])
D = {}
for s in syms:
    m = [(G[d][s]["t"] > R.W0) & (G[d][s]["t"] <= R.W1) for d in R.TRAIN]
    D[s] = sum(G[d][s]["depth_ns"][k].sum() for d, k in zip(R.TRAIN, m)) / \
        sum(G[d][s]["valid_ns"][k].sum() for d, k in zip(R.TRAIN, m))
R.D = D  # not used by sample(), kept for clarity
c_s, num, den = {}, {}, {}
for s in syms:
    v = np.concatenate([G[d][s]["spread"][(G[d][s]["t"] > R.W0) & (G[d][s]["t"] <= R.W1)] for d in R.TRAIN])
    c_s[s] = np.nanmean(v) + 0.6
for d in R.TRAIN:
    for r in csv.DictReader(open(f"results/raw/m5-audit/spread/{d}.csv")):
        num[r["symbol"]] = num.get(r["symbol"], 0) + float(r["spread_ticks"]) * float(r["valid_s"])
        den[r["symbol"]] = den.get(r["symbol"], 0) + float(r["valid_s"])
c_t = {s: num[s] / den[s] + 0.6 for s in syms}


def fit(days, s):
    xs, ys = [], []
    for d in days:
        _, x, y, ok = R.sample(G[d][s], D[s], 10, 1)
        xs.append(x[ok]), ys.append(y[ok])
    return R.ols(np.concatenate(xs), np.concatenate(ys))


for label, fit_days, days in (("validation", R.TRAIN, [R.VAL]), ("test", R.TRAIN + [R.VAL], R.TEST)):
    models = {s: fit(fit_days, s) for s in syms}
    for d in days:
        for th in THETAS:
            a, b = set(), set()
            for s in syms:
                ts, x, _, _ = R.sample(G[d][s], D[s], 10, 1)
                yh = models[s][0] + models[s][1] * x
                a |= {(s, int(t)) for t in ts[np.abs(yh) > th * c_s[s]]}
                b |= {(s, int(t)) for t in ts[np.abs(yh) > th * c_t[s]]}
            print(f"{label} {d} theta={th}: sampled-c signals={len(a)} time-weighted-c signals={len(b)} "
                  f"identical={a == b} only_sampled={sorted(a - b)[:5]} only_tw={sorted(b - a)[:5]}")
