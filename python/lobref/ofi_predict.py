"""M5 step 5.3: does OFI over the last w seconds predict the mid change over the next h seconds?
Definitions follow research/prereg/EVAL_PLAN.md section 4.

    python -m lobref.ofi_predict choose --train <grids> --val <grid> --out dir
        fits on train, scores every lookback w on the validation day, picks w per horizon
    python -m lobref.ofi_predict test --train <grids> --val <grid> --test <grids> --choices CHOICES.md --out dir
        refits on train + validation with the recorded w, scores the test days once, with block-bootstrap CIs

Grids are the per-second CSVs from cpp/apps/ofi_grid.cpp. OFI is normalised by the
train-day depth D (section 2); D comes from the train grids in both commands.
"""
from __future__ import annotations

import argparse
import os
import re
import sys

import numpy as np

from lobref.ofi_research import WINDOW, load_grid, mean_depth

HORIZONS = (1, 10, 60)
LOOKBACKS = (1, 5, 10, 30, 60)
PRIMARY_H = 10
BLOCK_S = 300        # 5-minute blocks (primary)
BLOCK_SENS_S = 900   # 15-minute blocks (sensitivity, primary horizon only)


class Series:
    """One symbol on one day: mid (ticks, NaN if the quote is invalid) and cumulative OFI by grid row."""

    def __init__(self, g: dict):
        t = np.asarray(g["t"], dtype=np.int64)
        if len(t) == 0 or np.any(np.diff(t) != 1):
            raise ValueError("grid rows must be consecutive seconds")
        self.t0 = int(t[0])
        self.mid = np.array([np.nan if m is None else m for m in g["mid"]], dtype=np.float64)
        # float64 holds these integer sums exactly (a day's |OFI| total is far below 2^53)
        self.cum = np.cumsum(np.asarray(g["ofi"], dtype=np.float64))


def points(s: Series, D: float, h: int, w: int, window=WINDOW):
    """Every second t with t and t + h in the window: x = OFI over (t - w, t] / D, y = mid(t + h) - mid(t).
    ok marks points whose two mids are valid."""
    ts = np.arange(window[0], window[1] - h + 1)
    r = ts - s.t0
    if r[0] - w < 0 or r[-1] + h >= len(s.mid):
        raise ValueError("grid does not cover the window plus lookback and horizon")
    y = s.mid[r + h] - s.mid[r]
    x = (s.cum[r] - s.cum[r - w]) / D
    ok = ~np.isnan(y)
    return x, np.where(ok, y, 0.0), ok


def fit(x: np.ndarray, y: np.ndarray) -> dict:
    """OLS y = a + b x; also the fitting-sample target mean (the Campbell-Thompson benchmark)."""
    mx, my = x.mean(), y.mean()
    sxx = float(((x - mx) ** 2).sum())
    b = float(((x - mx) * (y - my)).sum()) / sxx
    return {"a": float(my - b * mx), "b": b, "ybar": float(my), "n": int(len(x))}


def rank_avg(a: np.ndarray) -> np.ndarray:
    """Ranks 1..n, ties get the average of the ranks they span."""
    _, inv, cnt = np.unique(a, return_inverse=True, return_counts=True)
    upper = np.cumsum(cnt)
    return (upper - (cnt - 1) / 2.0)[inv]


def spearman(a: np.ndarray, b: np.ndarray) -> float:
    if len(a) < 2:
        return float("nan")
    ra, rb = rank_avg(a), rank_avg(b)
    sa, sb = ra.std(), rb.std()
    if sa == 0 or sb == 0:
        return float("nan")
    return float(((ra - ra.mean()) * (rb - rb.mean())).mean() / (sa * sb))


class Scored:
    """One symbol over a set of days, with a frozen model: arrays aligned on (day, t)."""

    def __init__(self, series: list[Series], D: float, h: int, w: int, model: dict, window=WINDOW):
        xs, ys, oks, self.day_len = [], [], [], []
        for s in series:
            x, y, ok = points(s, D, h, w, window)
            xs.append(x), ys.append(y), oks.append(ok)
            self.day_len.append(len(x))
        x, self.y, self.ok = np.concatenate(xs), np.concatenate(ys), np.concatenate(oks)
        self.yhat = model["a"] + model["b"] * x
        self.e2 = np.where(self.ok, (self.y - self.yhat) ** 2, 0.0)
        self.d2 = np.where(self.ok, (self.y - model["ybar"]) ** 2, 0.0)
        self.elig = self.ok & (self.y != 0) & (self.yhat != 0)
        self.hit = self.elig & (np.sign(self.y) == np.sign(self.yhat))


def metrics(sc: list[Scored], idx: np.ndarray | None = None) -> dict:
    """Pooled over the given symbols: OOS R^2 (pooled sums of squares), Spearman IC, hit rate.
    idx (optional) selects/resamples points; the same idx applies to every symbol."""
    take = (lambda a: a) if idx is None else (lambda a: a[idx])
    num = sum(float(take(s.e2).sum()) for s in sc)
    den = sum(float(take(s.d2).sum()) for s in sc)
    ok = [take(s.ok) for s in sc]
    yh = np.concatenate([take(s.yhat)[o] for s, o in zip(sc, ok)])
    y = np.concatenate([take(s.y)[o] for s, o in zip(sc, ok)])
    elig = sum(int(take(s.elig).sum()) for s in sc)
    hits = sum(int(take(s.hit).sum()) for s in sc)
    return {"r2": 1 - num / den if den else float("nan"), "ic": spearman(yh, y),
            "hit": hits / elig if elig else float("nan"), "n": int(sum(int(o.sum()) for o in ok))}


def block_index(day_len: list[int], block: int, rng: np.random.Generator) -> np.ndarray:
    """Moving-block resample within each day: ceil(n / block) blocks of consecutive points with
    uniform starts in [0, n - block], concatenated and cut to n. Indices are into the days concatenated."""
    out, off = [], 0
    for n in day_len:
        if n < block:
            raise ValueError("day shorter than one block")
        k = -(-n // block)
        starts = rng.integers(0, n - block + 1, size=k)
        out.append(off + (starts[:, None] + np.arange(block)).ravel()[:n])
        off += n
    return np.concatenate(out)


def bootstrap(groups: dict[str, list[Scored]], day_len: list[int], block: int, B: int, seed: int) -> dict:
    """For every named group of symbols, the metrics on B resamples. One block draw per resample,
    shared by all symbols and groups (keeps cross-sectional dependence); models and ybar stay fixed."""
    rng = np.random.default_rng(seed)
    out = {g: {"r2": [], "ic": [], "hit": []} for g in groups}
    for _ in range(B):
        idx = block_index(day_len, block, rng)
        for g, sc in groups.items():
            m = metrics(sc, idx)
            for k in ("r2", "ic", "hit"):
                out[g][k].append(m[k])
    return {g: {k: np.asarray(v) for k, v in d.items()} for g, d in out.items()}


def ci(v: np.ndarray) -> tuple[float, float]:
    v = v[~np.isnan(v)]
    lo, hi = np.percentile(v, [2.5, 97.5])
    return float(lo), float(hi)


# ---------------------------------------------------------------- data plumbing

def load_days(paths: list[str]) -> dict[str, list[Series]]:
    """symbol -> list of Series, one per path, in path order."""
    out: dict[str, list[Series]] = {}
    for p in paths:
        for sym, g in load_grid(p).items():
            out.setdefault(sym, []).append(Series(g))
    n = {len(v) for v in out.values()}
    if n != {len(paths)}:
        raise ValueError("every symbol must appear on every day")
    return out


def fit_models(days: dict[str, list[Series]], D: dict[str, float], h: int, w: int, window=WINDOW) -> dict:
    models = {}
    for sym, ss in days.items():
        parts = [points(s, D[sym], h, w, window) for s in ss]
        x = np.concatenate([p[0][p[2]] for p in parts])
        y = np.concatenate([p[1][p[2]] for p in parts])
        models[sym] = fit(x, y)
    return models


def score(days: dict[str, list[Series]], D: dict[str, float], h: int, w: int, models: dict,
          window=WINDOW) -> dict[str, Scored]:
    return {sym: Scored(ss, D[sym], h, w, models[sym], window) for sym, ss in days.items()}


def choose(train: dict, val: dict, D: dict, horizons=HORIZONS, lookbacks=LOOKBACKS, window=WINDOW):
    """Fit on train, score on validation; per horizon the w with the highest pooled validation OOS R^2."""
    table, chosen = [], {}
    for h in horizons:
        best = None
        for w in lookbacks:
            sc = score(val, D, h, w, fit_models(train, D, h, w, window), window)
            m = metrics(list(sc.values()))
            per = {s: metrics([v])["r2"] for s, v in sorted(sc.items())}
            table.append({"h": h, "w": w, **m, "per_symbol_r2": per})
            if best is None or m["r2"] > best[1]:
                best = (w, m["r2"])
        chosen[h] = best[0]
    return table, chosen


def parse_choices(path: str) -> dict[int, int]:
    """Reads the line `w_by_h: 1=a, 10=b, 60=c` from CHOICES.md."""
    for line in open(path):
        m = re.match(r"^\s*w_by_h:\s*(.+)$", line)
        if m:
            got = {int(k): int(v) for k, v in (kv.split("=") for kv in m.group(1).replace(" ", "").split(","))}
            if set(got) != set(HORIZONS) or not set(got.values()) <= set(LOOKBACKS):
                raise ValueError(f"bad w_by_h line: {line.strip()}")
            return got
    raise ValueError(f"no w_by_h line in {path}")


def main() -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("choose")
    c.add_argument("--train", nargs="+", required=True)
    c.add_argument("--val", required=True)
    c.add_argument("--out")
    t = sub.add_parser("test")
    t.add_argument("--train", nargs="+", required=True)
    t.add_argument("--val", required=True)
    t.add_argument("--test", nargs="+", required=True)
    t.add_argument("--choices", required=True)
    t.add_argument("--tickers", default=os.path.join(os.path.dirname(__file__), "..", "..", "config",
                                                     "m5_tickers.csv"))
    t.add_argument("--boot", type=int, default=2000)
    t.add_argument("--seed", type=int, default=1)
    t.add_argument("--out")
    a = ap.parse_args()

    D = mean_depth([load_grid(p) for p in a.train])
    train = load_days(a.train)
    val = load_days([a.val])
    lines = []
    if a.cmd == "choose":
        table, chosen = choose(train, val, D)
        lines.append(f"train={len(a.train)} days, validation={os.path.basename(a.val)}; pooled validation OOS R2")
        lines.append(f"{'h':>4}{'w':>4}{'OOS R2':>10}{'IC':>8}{'hit':>7}{'n':>8}   per symbol OOS R2")
        for r in table:
            per = " ".join(f"{s}={v:.3f}" for s, v in r["per_symbol_r2"].items())
            lines.append(f"{r['h']:>3}s{r['w']:>3}s{r['r2']:10.4f}{r['ic']:8.3f}{r['hit']:7.3f}{r['n']:8d}   {per}")
        lines.append("w_by_h: " + ", ".join(f"{h}={w}" for h, w in chosen.items()))
    else:
        import csv
        w_by_h = parse_choices(a.choices)
        tiers: dict[str, list[str]] = {}
        for r in csv.DictReader(open(a.tickers)):
            tiers.setdefault(r["tier"], []).append(r["symbol"])
        test = load_days(a.test)
        fit_days = {s: train[s] + val[s] for s in train}
        lines.append(f"fit on {len(a.train)} train + 1 validation day; test={len(a.test)} days; w_by_h={w_by_h}; "
                     f"B={a.boot} seed={a.seed}; 95% percentile CIs, {BLOCK_S // 60}-minute blocks")
        lines.append(f"{'h':>4}{'group':>8}{'OOS R2':>10}{'CI':>22}{'IC':>8}{'CI':>20}{'hit':>7}{'CI':>18}{'n':>9}")
        decision = None
        for h in HORIZONS:
            w = w_by_h[h]
            models = fit_models(fit_days, D, h, w)
            sc = score(test, D, h, w, models)
            groups = {"pooled": list(sc.values())}
            groups.update({tier: [sc[s] for s in syms] for tier, syms in tiers.items()})
            groups.update({s: [v] for s, v in sorted(sc.items())})
            day_len = next(iter(sc.values())).day_len
            boot = bootstrap(groups, day_len, BLOCK_S, a.boot, a.seed)
            for g, members in groups.items():
                m = metrics(members)
                r2c, icc, hc = ci(boot[g]["r2"]), ci(boot[g]["ic"]), ci(boot[g]["hit"])
                lines.append(f"{h:>3}s{g:>8}{m['r2']:10.4f}  [{r2c[0]:8.4f},{r2c[1]:8.4f}]{m['ic']:8.3f}"
                             f"  [{icc[0]:6.3f},{icc[1]:6.3f}]{m['hit']:7.3f}  [{hc[0]:5.3f},{hc[1]:5.3f}]{m['n']:9d}")
                if h == PRIMARY_H and g == "pooled":
                    decision = (m["r2"], r2c)
            if h == PRIMARY_H:
                sens = bootstrap({"pooled": groups["pooled"]}, day_len, BLOCK_SENS_S, a.boot, a.seed)
                lines.append(f"     sensitivity, {BLOCK_SENS_S // 60}-minute blocks: pooled OOS R2 CI "
                             f"[{ci(sens['pooled']['r2'])[0]:.4f}, {ci(sens['pooled']['r2'])[1]:.4f}]")
            lines.append("     models: " + " ".join(f"{s}:b={m['b']:.4g},ybar={m['ybar']:.3g}"
                                                     for s, m in sorted(models.items())))
        r2, (lo, hi) = decision
        lines.append(f"PRIMARY (h={PRIMARY_H} s, pooled OOS R2): {r2:.4f} [{lo:.4f}, {hi:.4f}] -> "
                     f"{'PREDICTIVE (lower bound > 0)' if lo > 0 else 'NOT SHOWN (lower bound <= 0)'}")
    text = "\n".join(lines) + "\n"
    print(text, end="")
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        open(os.path.join(a.out, f"predictive_{a.cmd}.txt"), "w").write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
