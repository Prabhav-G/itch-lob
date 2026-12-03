"""Transaction cost analysis of the execution-algorithm runs (M4e).

Inputs per run, and nothing else: the binary audit log (every child order and
fill, tagged with its parent id) and the per-parent results CSV written by
cpp/apps/exec_run.cpp (the parent, and market benchmarks the simulator saw:
arrival quote, deadline quote, interval volume and notional, and the quote at
each fill summed per parent). Fills, fill notional and the passive/aggressive
split are rebuilt from the audit log by lobref.exec_check, which also checks
the run (no over-commit, nothing outside a window, log == CSV); a run with any
check error is refused.

Per parent (side sign s = +1 buy, -1 sell; prices in ITCH units, 1e-4 $):
  Q qty, F filled, U = Q - F unfilled, N fill notional
  A arrival mid, E deadline mid, V interval VWAP over [start, end]
  M mid notional of the fills: sum of qty x mid of the real book at each fill

  is_bps      implementation shortfall vs arrival mid, unfilled shares charged
              at the deadline mid (opportunity cost):
                s * ((N - F*A) + U*(E - A)) / (Q*A) * 1e4
  exec_bps    filled shares only: s * (N/F - A) / A * 1e4
  opp_bps     s * U * (E - A) / (Q*A) * 1e4,  so is = exec * F/Q + opp
  spread_bps  spread paid vs the mid at each fill, in bps of arrival mid:
                s * (N - M) / (F*A) * 1e4
  timing_bps  mid at fill vs arrival mid: s * (M/F - A) / A * 1e4,
              so exec = spread + timing exactly
  eff_spread_{passive,aggressive}_bps
              effective half-spread by fill kind, vs the fill-time mid:
                s * (N_k - M_k) / M_k * 1e4   (negative = earned the spread)
  vwap_bps    s * (N/F - V) / V * 1e4  (the market VWAP excludes our fills,
              which never trade in the replay)
  fill_rate, fill_rate_deadline, passive_share

Run aggregates are share-weighted means (weight Q for is/opp/fill rates,
F for filled-share metrics, the kind's shares for eff_spread_*), the same
weighting exec_run prints. Confidence intervals: percentile bootstrap over
parents (B resamples, fixed seed). The same resample indices are used for
every run, so differences between algorithms on the same parents are paired.
A cluster bootstrap over symbols (resampling whole symbols) is reported next
to it, because parents in the same name share market conditions.

    python -m lobref.tca <run dir> [--boot 10000] [--seed 1] [--out dir]
"""
from __future__ import annotations

import argparse
import csv
import math
import os
import random
import re
import sys
from dataclasses import dataclass, field

from lobref.exec_check import check

ALGOS = ("twap", "pov", "pa", "vwap")
MODELS = ("queue", "tradethrough", "touch")
RUN_RE = re.compile(r"^(twap|pov|pa|vwap)_(queue|tradethrough|touch)_lat(\d+)$")

# metric -> weight column
METRICS = {
    "is_bps": "qty",
    "exec_bps": "filled",
    "opp_bps": "qty",
    "spread_bps": "filled",
    "timing_bps": "filled",
    "vwap_bps": "vwap_w",
    "eff_spread_passive_bps": "passive_shares",
    "eff_spread_aggressive_bps": "aggressive_shares",
    "fill_rate": "qty",
    "fill_rate_deadline": "qty",
    "passive_share": "filled",
}


@dataclass
class ParentTca:
    id: int
    symbol: str
    side: str
    qty: int
    filled: int
    passive_shares: int
    aggressive_shares: int
    vwap_w: int  # filled shares if the window had market volume, else 0
    values: dict = field(default_factory=dict)  # metric -> value (nan = undefined)


def parent_metrics(p: dict, fills: dict) -> ParentTca:
    """Per-parent TCA from one results-CSV row and its audit-log fills."""
    s = 1.0 if p["side"] == "B" else -1.0
    Q = int(p["qty"])
    F = fills["filled"]
    U = Q - F
    N = fills["fill_notional"]
    A = (int(p["arrival_bid"]) + int(p["arrival_ask"])) / 2.0
    eb, ea = int(p["end_bid"]), int(p["end_ask"])
    E = (eb + ea) / 2.0 if eb and ea else math.nan
    dv = int(p["vol_end"]) - int(p["vol_start"])
    V = (int(p["notional_end"]) - int(p["notional_start"])) / dv if dv > 0 else math.nan
    qp, qa = int(p["quote_sum_passive"]), int(p["quote_sum_aggressive"])
    unquoted = int(p["unquoted_shares"])
    Mp, Ma = qp / 2.0, qa / 2.0
    Np, Na = fills["passive_notional"], fills["aggressive_notional"]
    nan = math.nan
    v = {}
    opp = 0.0 if U == 0 else (s * U * (E - A) / (Q * A) * 1e4 if not math.isnan(E) else nan)
    v["opp_bps"] = opp
    if F > 0:
        v["exec_bps"] = s * (N / F - A) / A * 1e4
        v["vwap_bps"] = s * (N / F - V) / V * 1e4 if not math.isnan(V) else nan
        if unquoted == 0:
            M = Mp + Ma
            v["spread_bps"] = s * (N - M) / (F * A) * 1e4
            v["timing_bps"] = s * (M / F - A) / A * 1e4
        else:  # fills without a two-sided quote can't be split
            v["spread_bps"] = v["timing_bps"] = nan
        v["passive_share"] = fills["passive_shares"] / F
    else:
        v["exec_bps"] = v["vwap_bps"] = v["spread_bps"] = v["timing_bps"] = v["passive_share"] = nan
    v["is_bps"] = (v["exec_bps"] * F / Q if F else 0.0) + opp
    ok_kind = unquoted == 0
    v["eff_spread_passive_bps"] = s * (Np - Mp) / Mp * 1e4 if ok_kind and fills["passive_shares"] else nan
    v["eff_spread_aggressive_bps"] = s * (Na - Ma) / Ma * 1e4 if ok_kind and fills["aggressive_shares"] else nan
    v["fill_rate"] = F / Q
    v["fill_rate_deadline"] = int(p["filled_at_deadline"]) / Q
    return ParentTca(int(p["id"]), p["symbol"], p["side"], Q, F, fills["passive_shares"], fills["aggressive_shares"],
                     F if not math.isnan(V) else 0, v)


def load_run(audit_path: str, results_path: str) -> list[ParentTca]:
    out = check(audit_path, results_path)
    if out["errors"]:
        raise ValueError(f"{results_path}: {len(out['errors'])} check errors, first: {out['errors'][0]}")
    rows = list(csv.DictReader(open(results_path)))
    res = []
    for p in rows:
        if p["status"] == "skipped":
            continue
        res.append(parent_metrics(p, out["per_parent"][int(p["id"])]))
    return res


def weighted(parents: list[ParentTca], metric: str) -> tuple[list[float], list[float]]:
    """(w*x, w) per parent; parents where the metric is undefined get w = 0."""
    wcol = METRICS[metric]
    wx, ws = [], []
    for p in parents:
        x = p.values[metric]
        w = float(getattr(p, wcol))
        if math.isnan(x) or w == 0:
            wx.append(0.0)
            ws.append(0.0)
        else:
            wx.append(w * x)
            ws.append(w)
    return wx, ws


def wmean(wx: list[float], ws: list[float]) -> float:
    t = sum(ws)
    return sum(wx) / t if t else math.nan


class Bootstrap:
    """Fixed resample indices, shared by every statistic so comparisons are paired.

    iid: resample parents. cluster: resample symbols, taking all their parents."""

    def __init__(self, parents: list[ParentTca], boot: int, seed: int):
        n = len(parents)
        rng = random.Random(seed)
        self.iid = [[rng.randrange(n) for _ in range(n)] for _ in range(boot)]
        syms = sorted({p.symbol for p in parents})
        members = {s: [i for i, p in enumerate(parents) if p.symbol == s] for s in syms}
        rng = random.Random(seed + 1)
        self.cluster = []
        for _ in range(boot):
            idx = []
            for _ in syms:
                idx.extend(members[syms[rng.randrange(len(syms))]])
            self.cluster.append(idx)
        self.key = [(p.id, p.symbol) for p in parents]

    def ci(self, wx: list[float], ws: list[float], kind: str = "iid", level: float = 0.95):
        draws = []
        for idx in getattr(self, kind):
            t = 0.0
            sx = 0.0
            for j in idx:
                t += ws[j]
                sx += wx[j]
            if t:
                draws.append(sx / t)
        if not draws:
            return math.nan, math.nan, math.nan
        draws.sort()
        k = len(draws)
        lo = draws[max(0, int(math.floor((1 - level) / 2 * k)))]
        hi = draws[min(k - 1, int(math.ceil((1 + level) / 2 * k)) - 1)]
        mu = sum(draws) / k
        se = math.sqrt(sum((d - mu) ** 2 for d in draws) / (k - 1)) if k > 1 else math.nan
        return lo, hi, se


def paired(a: list[ParentTca], b: list[ParentTca], metric: str) -> tuple[list[float], list[float]]:
    """Per-parent a - b, weighted by the parent quantity (the same in both runs).
    Parents where either value is undefined are dropped (w = 0)."""
    wx, ws = [], []
    for pa, pb in zip(a, b):
        assert pa.id == pb.id and pa.qty == pb.qty, "runs must be on the same parents in the same order"
        x, y = pa.values[metric], pb.values[metric]
        if math.isnan(x) or math.isnan(y):
            wx.append(0.0)
            ws.append(0.0)
        else:
            wx.append(pa.qty * (x - y))
            ws.append(float(pa.qty))
    return wx, ws


def discover(run_dir: str) -> dict[tuple[str, str, int], tuple[str, str]]:
    runs = {}
    for f in sorted(os.listdir(run_dir)):
        if not f.endswith(".csv"):
            continue
        m = RUN_RE.match(f[:-4])
        if not m:
            continue
        audit = os.path.join(run_dir, f[:-4] + ".audit.bin.gz")
        if not os.path.exists(audit):
            audit = audit[:-3]
        runs[(m.group(1), m.group(2), int(m.group(3)))] = (audit, os.path.join(run_dir, f))
    return runs


def analyse(run_dir: str, boot: int = 10000, seed: int = 1) -> dict:
    runs = {k: load_run(*v) for k, v in discover(run_dir).items()}
    if not runs:
        raise ValueError(f"no runs in {run_dir}")
    first = next(iter(runs.values()))
    for k, ps in runs.items():
        if [(p.id, p.qty) for p in ps] != [(p.id, p.qty) for p in first]:
            raise ValueError(f"run {k} is not on the same parents")
    bs = Bootstrap(first, boot, seed)
    run_rows = []
    for (algo, model, lat), ps in sorted(runs.items(), key=lambda kv: (ALGOS.index(kv[0][0]),
                                                                       MODELS.index(kv[0][1]), kv[0][2])):
        row = {"algo": algo, "model": model, "lat_ns": lat, "parents": len(ps),
               "qty": sum(p.qty for p in ps), "filled": sum(p.filled for p in ps)}
        for m in METRICS:
            wx, ws = weighted(ps, m)
            row[m] = wmean(wx, ws)
            row[m + "_n"] = sum(1 for w in ws if w)
            lo, hi, se = bs.ci(wx, ws, "iid")
            row[m + "_lo"], row[m + "_hi"], row[m + "_se"] = lo, hi, se
            lo, hi, _ = bs.ci(wx, ws, "cluster")
            row[m + "_clo"], row[m + "_chi"] = lo, hi
        run_rows.append(row)
    pair_rows = []
    lats = sorted({k[2] for k in runs})
    comparisons = [("pov", "twap"), ("pa", "twap"), ("pa", "pov"), ("vwap", "twap"), ("vwap", "pov")]
    for model in MODELS:
        for lat in lats:
            for a, b in comparisons:
                if (a, model, lat) not in runs or (b, model, lat) not in runs:
                    continue
                for m in ("is_bps", "vwap_bps", "spread_bps", "timing_bps"):
                    wx, ws = paired(runs[(a, model, lat)], runs[(b, model, lat)], m)
                    lo, hi, se = bs.ci(wx, ws, "iid")
                    clo, chi, _ = bs.ci(wx, ws, "cluster")
                    pair_rows.append({"compare": f"{a}-{b}", "model": model, "lat_ns": lat, "metric": m,
                                      "diff": wmean(wx, ws), "lo": lo, "hi": hi, "se": se, "clo": clo, "chi": chi,
                                      "n": sum(1 for w in ws if w)})
    # fill-model sensitivity: the same algorithm, optimistic minus pessimistic model
    for algo in ALGOS:
        for lat in lats:
            if (algo, "touch", lat) in runs and (algo, "tradethrough", lat) in runs:
                wx, ws = paired(runs[(algo, "touch", lat)], runs[(algo, "tradethrough", lat)], "is_bps")
                lo, hi, se = bs.ci(wx, ws, "iid")
                clo, chi, _ = bs.ci(wx, ws, "cluster")
                pair_rows.append({"compare": f"{algo}:touch-tradethrough", "model": "-", "lat_ns": lat,
                                  "metric": "is_bps", "diff": wmean(wx, ws), "lo": lo, "hi": hi, "se": se,
                                  "clo": clo, "chi": chi, "n": sum(1 for w in ws if w)})
    parent_rows = []
    for (algo, model, lat), ps in sorted(runs.items()):
        for p in ps:
            r = {"algo": algo, "model": model, "lat_ns": lat, "id": p.id, "symbol": p.symbol, "side": p.side,
                 "qty": p.qty, "filled": p.filled, "passive_shares": p.passive_shares,
                 "aggressive_shares": p.aggressive_shares}
            r.update(p.values)
            parent_rows.append(r)
    return {"runs": run_rows, "pairs": pair_rows, "parents": parent_rows, "boot": boot, "seed": seed,
            "n_parents": len(first), "n_symbols": len({p.symbol for p in first})}


def write_csv(path: str, rows: list[dict]) -> None:
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        for r in rows:
            w.writerow({k: (f"{v:.6f}" if isinstance(v, float) else v) for k, v in r.items()})


def summary(out: dict) -> str:
    L = [f"parents={out['n_parents']} symbols={out['n_symbols']} bootstrap={out['boot']} seed={out['seed']} "
         f"(95% percentile CIs: [iid over parents] {{cluster over symbols}})", ""]
    L.append(f"{'run':<26}{'IS bps':>8}  {'95% CI':<16}{'cluster CI':<18}{'vs VWAP':>8}  {'spread':>7}"
             f"{'timing':>8}{'fill':>7}{'passive':>8}")
    for r in out["runs"]:
        name = f"{r['algo']}_{r['model']}_lat{r['lat_ns']}"
        L.append(f"{name:<26}{r['is_bps']:8.2f}  [{r['is_bps_lo']:5.2f},{r['is_bps_hi']:6.2f}]  "
                 f"{{{r['is_bps_clo']:5.2f},{r['is_bps_chi']:6.2f}}}  {r['vwap_bps']:8.2f}  {r['spread_bps']:7.2f}"
                 f"{r['timing_bps']:8.2f}{r['fill_rate']:7.3f}{r['passive_share']:8.3f}")
    L += ["", "effective half-spread vs fill-time mid, bps (passive / aggressive; negative = earned):"]
    for r in out["runs"]:
        name = f"{r['algo']}_{r['model']}_lat{r['lat_ns']}"
        L.append(f"  {name:<26}{r['eff_spread_passive_bps']:8.2f} (n={r['eff_spread_passive_bps_n']:3d})"
                 f"{r['eff_spread_aggressive_bps']:8.2f} (n={r['eff_spread_aggressive_bps_n']:3d})")
    L += ["", "paired differences (a - b, same parents), bps:"]
    for r in out["pairs"]:
        sig = "excl 0" if (r["lo"] > 0 or r["hi"] < 0) else "incl 0"
        csig = "excl 0" if (r["clo"] > 0 or r["chi"] < 0) else "incl 0"
        L.append(f"  {r['compare']:<26}{r['model']:<13}lat{r['lat_ns']:<8}{r['metric']:<11}{r['diff']:7.2f} "
                 f"[{r['lo']:6.2f},{r['hi']:6.2f}] {sig}  {{{r['clo']:6.2f},{r['chi']:6.2f}}} {csig}")
    return "\n".join(L) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--boot", type=int, default=10000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--out", default=None, help="write tca_runs.csv, tca_pairs.csv, tca_parents.csv, tca.txt")
    a = ap.parse_args()
    out = analyse(a.run_dir, a.boot, a.seed)
    text = summary(out)
    print(text, end="")
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        write_csv(os.path.join(a.out, "tca_runs.csv"), out["runs"])
        write_csv(os.path.join(a.out, "tca_pairs.csv"), out["pairs"])
        write_csv(os.path.join(a.out, "tca_parents.csv"), out["parents"])
        with open(os.path.join(a.out, "tca.txt"), "w") as f:
            f.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
