"""Full-precision values of the step 5.3 primary horizon (h = 10 s) for the README figure.

predictive_test.txt prints 4 decimals, too coarse to plot R^2 values of order 1e-4. This reruns the
same computation as `python -m lobref.ofi_predict test` for h = 10 only (same frozen functions, same
fit days, w from CHOICES.md, B = 2000, seed 1, so the same bootstrap draws) and writes every group's
estimate and 95% CI at full precision. It is a recomputation of numbers already reported once (R-066),
not a new test; the script checks that its values round to the printed ones.

    cd python && uv run python ../scripts/m5_primary_precise.py
"""
import csv
import os
import re
import sys

from lobref.ofi_predict import (BLOCK_S, PRIMARY_H, bootstrap, ci, fit_models, load_days, metrics,
                                parse_choices, score)
from lobref.ofi_research import load_grid, mean_depth

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
G = lambda d: os.path.join(ROOT, "data/derived", f"{d}-ofi.csv")  # noqa: E731
TRAIN = [G(d) for d in ("S120825", "S120925", "S121025", "S121125", "S121225")]
VAL, TEST = G("S121625"), [G("S121725"), G("S121825")]
OUT = os.path.join(ROOT, "results/raw/m5-test/predict/primary_h10_precise.csv")
PRINTED = os.path.join(ROOT, "results/raw/m5-test/predict/predictive_test.txt")


def main():
    w = parse_choices(os.path.join(ROOT, "research/prereg/CHOICES.md"))[PRIMARY_H]
    D = mean_depth([load_grid(p) for p in TRAIN])
    train, val, test = load_days(TRAIN), load_days([VAL]), load_days(TEST)
    models = fit_models({s: train[s] + val[s] for s in train}, D, PRIMARY_H, w)
    sc = score(test, D, PRIMARY_H, w, models)
    tiers = {}
    for r in csv.DictReader(open(os.path.join(ROOT, "config/m5_tickers.csv"))):
        tiers.setdefault(r["tier"], []).append(r["symbol"])
    groups = {"pooled": list(sc.values())}
    groups.update({t: [sc[s] for s in syms] for t, syms in tiers.items()})
    groups.update({s: [v] for s, v in sorted(sc.items())})
    boot = bootstrap(groups, next(iter(sc.values())).day_len, BLOCK_S, 2000, 1)
    rows = []
    for g, members in groups.items():
        m = metrics(members)
        lo, hi = ci(boot[g]["r2"])
        rows.append({"group": g, "r2": m["r2"], "r2_lo": lo, "r2_hi": hi, "ic": m["ic"], "hit": m["hit"], "n": m["n"]})
    printed = {}
    for line in open(PRINTED):
        mm = re.match(r"^\s*10s\s+(\S+)\s+(-?[\d.]+)\s+\[\s*(-?[\d.]+),\s*(-?[\d.]+)\]", line)
        if mm:
            printed[mm.group(1)] = tuple(float(mm.group(i)) for i in (2, 3, 4))
    bad = [r["group"] for r in rows
           if tuple(float(f"{r[k]:.4f}") for k in ("r2", "r2_lo", "r2_hi")) != printed[r["group"]]]
    with open(OUT, "w", newline="") as f:
        wr = csv.DictWriter(f, fieldnames=list(rows[0]))
        wr.writeheader()
        for r in rows:
            wr.writerow({k: (f"{v:.10g}" if isinstance(v, float) else v) for k, v in r.items()})
    print(f"wrote {OUT}; groups={len(rows)}; differ from predictive_test.txt after rounding: {bad or 'none'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
