"""M5 step 5.4: signals for the C++ strategy (cpp/apps/ofi_trade.cpp) and the P&L analysis of its trades.
Definitions follow research/prereg/EVAL_PLAN.md section 5.

    python -m lobref.ofi_strategy signals --train <grids> [--val <grid>] --day <grid> --w W --out signals.csv
        model fit on --train (plus --val if given), h = 10 s, lookback w; D and c from the train grids.
        Writes symbol,t,yhat,c for every second t of the day's window (t + 10 s inside it) with |yhat| > 0.5 c,
        the smallest theta; ofi_trade applies the chosen theta.
    python -m lobref.ofi_strategy pnl <trades.csv>... --grids <grid>... [--boot B --seed S] [--out file]
        net P&L per trade with fees, block-bootstrap CIs, intraday Sharpe; trades files and grids pair up by day.

c (ticks) = the ticker's time-weighted mean spread over the train days + 2 x the take fee in ticks (0.6).
The mean spread is the average over every second of the train windows of the quoted spread at that second,
i.e. the time average sampled once a second.
"""
from __future__ import annotations

import argparse
import csv
import math
import os
import sys

import numpy as np

from lobref.ofi_predict import Series, block_index, fit_models, load_days, points
from lobref.ofi_research import TICK, WINDOW, load_grid, mean_depth

H = 10
THETAS = (0.5, 1.0, 1.5, 2.0)
TAKE_FEE = 0.0030                        # $ per share removed
REBATE = {"SPY": 0.0018, "IWM": 0.0018}  # Tape B; every other research ticker is Tape C
REBATE_C = 0.0013
COST_FEE_TICKS = 2 * TAKE_FEE / 0.01     # 0.6 ticks
PX = 10_000                              # ITCH price units per dollar
BLOCK_S = 300


def mean_spread_ticks(grid_paths: list[str], window=WINDOW) -> dict[str, float]:
    tot, n = {}, {}
    for p in grid_paths:
        for r in csv.DictReader(open(p)):
            t = int(r["t"])
            if not (window[0] < t <= window[1]):
                continue
            b, a = int(r["bid"]), int(r["ask"])
            if b and a and a > b:
                s = r["symbol"]
                tot[s] = tot.get(s, 0.0) + (a - b) / TICK
                n[s] = n.get(s, 0) + 1
    return {s: tot[s] / n[s] for s in tot}


def signals(train: list[str], val: str | None, day: str, w: int, window=WINDOW):
    D = mean_depth([load_grid(p) for p in train], window)
    fit_paths = train + ([val] if val else [])
    models = fit_models(load_days(fit_paths), D, H, w, window)
    c = {s: v + COST_FEE_TICKS for s, v in mean_spread_ticks(train, window).items()}
    day_series = load_days([day])
    rows = []
    ts = np.arange(window[0], window[1] - H + 1)
    for sym in sorted(day_series):
        x, _, _ = points(day_series[sym][0], D[sym], H, w, window)
        yhat = models[sym]["a"] + models[sym]["b"] * x
        keep = np.abs(yhat) > min(THETAS) * c[sym]
        rows += [(sym, int(t), float(y), c[sym]) for t, y in zip(ts[keep], yhat[keep])]
    rows.sort(key=lambda r: (r[1], r[0]))
    return rows, models, c, D


# ---------------------------------------------------------------- P&L

def trade_pnl(r: dict) -> dict:
    """Dollar P&L of one trade row from ofi_trade. Long: sell proceeds - cost; short: the reverse.
    Stranded shares are valued at the mid when the exit gave up (one side if only one is quoted)."""
    s = 1 if r["side"] == "B" else -1
    q_in = int(r["entry_filled"])
    if q_in == 0:
        return {}
    entry = int(r["entry_notional"])
    exit_ = int(r["exit_notional"])
    stranded = int(r["stranded"])
    mb, ma = int(r["mark_bid"]), int(r["mark_ask"])
    mark = (mb + ma) / 2 if mb and ma else (mb or ma)
    stranded_value = stranded * mark
    gross = s * (exit_ + stranded_value - entry) / PX
    stranded_pnl = s * (stranded_value - stranded * entry / q_in) / PX if stranded else 0.0
    rebate = REBATE.get(r["symbol"], REBATE_C)
    fees = -TAKE_FEE * (q_in + int(r["exit_aggressive"])) + rebate * int(r["exit_passive"])
    net = gross + fees
    return {"symbol": r["symbol"], "t": int(r["t_ns"]) // 1_000_000_000, "side": s, "shares": q_in,
            "entry_usd": entry / PX, "gross": gross, "fees": fees, "net": net,
            "net_bps": net / (entry / PX) * 1e4, "stranded": stranded, "stranded_pnl": stranded_pnl,
            "retried": int(r["exit_attempts"]) > 1, "unmarked": bool(stranded and not mark),
            "sig_bid": int(r["sig_bid"]), "sig_ask": int(r["sig_ask"])}


def load_trades(path: str) -> list[dict]:
    return [p for p in (trade_pnl(r) for r in csv.DictReader(open(path))) if p]


def check_signal_quotes(trades: list[dict], grid_path: str) -> int:
    """Trades whose quote at the decision differs from the grid's quote at t (should be 0; see ofi_strategy.hpp)."""
    want = {(tr["symbol"], tr["t"]) for tr in trades}
    q = {}
    for r in csv.DictReader(open(grid_path)):
        k = (r["symbol"], int(r["t"]))
        if k in want:
            q[k] = (int(r["bid"]), int(r["ask"]))
    return sum(q.get((tr["symbol"], tr["t"])) != (tr["sig_bid"], tr["sig_ask"]) for tr in trades)


def audit_check(trades_csv: str, audit_path: str) -> list[str]:
    """Rebuild every trade's fills from the OMS audit log (lobref.audit_log, independent of the C++ that
    wrote the trades file) and compare: entry/exit shares and notional, exit shares by passive/aggressive,
    and a flat position in every symbol unless shares were stranded. Returns the differences found."""
    from lobref.audit_log import read
    rows = {int(r["trade"]): r for r in csv.DictReader(open(trades_csv))}
    got: dict[int, dict] = {k: {"ein": 0, "nin": 0, "eout": 0, "nout": 0, "pas": 0, "agg": 0} for k in rows}
    pos: dict[int, int] = {}
    for rec in read(audit_path):
        if rec.tag not in rows:
            return [f"audit record with unknown tag {rec.tag}"]
        if rec.event != "FILL":
            continue
        r = rows[rec.tag]
        g = got[rec.tag]
        entry = (rec.side == "buy") == (r["side"] == "B")
        g["ein" if entry else "eout"] += rec.qty
        g["nin" if entry else "nout"] += rec.qty * rec.price
        if not entry:
            g["agg" if rec.reason == 1 else "pas"] += rec.qty
        pos[rec.locate] = rec.position_after
    diff = []
    for k, r in rows.items():
        g = got[k]
        want = (int(r["entry_filled"]), int(r["entry_notional"]), int(r["exit_filled"]), int(r["exit_notional"]),
                int(r["exit_passive"]), int(r["exit_aggressive"]))
        have = (g["ein"], g["nin"], g["eout"], g["nout"], g["pas"], g["agg"])
        if want != have:
            diff.append(f"trade {k}: csv {want} audit {have}")
    stranded = sum(int(r["stranded"]) for r in rows.values())
    if stranded == 0 and any(pos.values()):
        diff.append(f"non-zero final positions {pos}")
    return diff


def timeline(day_trades: list[list[dict]], window=WINDOW):
    """Per day, per decision second t in the window (t + h inside it): net $ sum, bps sum, trade count."""
    ts0, n = window[0], window[1] - H - window[0] + 1
    out = []
    for trades in day_trades:
        net, bps, cnt = np.zeros(n), np.zeros(n), np.zeros(n)
        for tr in trades:
            k = tr["t"] - ts0
            if not 0 <= k < n:
                raise ValueError(f"trade at {tr['t']} outside the signal window")
            net[k] += tr["net"]
            bps[k] += tr["net_bps"]
            cnt[k] += 1
        out.append((net, bps, cnt))
    return out


def summary(day_trades: list[list[dict]], boot: int = 2000, seed: int = 1, window=WINDOW) -> dict:
    all_tr = [t for d in day_trades for t in d]
    n = len(all_tr)
    res = {"trades": n, "gross": sum(t["gross"] for t in all_tr), "fees": sum(t["fees"] for t in all_tr),
           "net": sum(t["net"] for t in all_tr),
           "net_per_trade": sum(t["net"] for t in all_tr) / n if n else float("nan"),
           "net_bps_per_trade": sum(t["net_bps"] for t in all_tr) / n if n else float("nan"),
           "retried_share": sum(t["retried"] for t in all_tr) / n if n else float("nan"),
           "stranded_trades": sum(t["stranded"] > 0 for t in all_tr),
           "stranded_pnl": sum(t["stranded_pnl"] for t in all_tr),
           "unmarked": sum(t["unmarked"] for t in all_tr)}
    tl = timeline(day_trades, window)
    net = np.concatenate([x[0] for x in tl])
    bps = np.concatenate([x[1] for x in tl])
    cnt = np.concatenate([x[2] for x in tl])
    # intraday Sharpe from 5-minute clock buckets of net P&L (not annualised)
    buckets = np.concatenate([np.add.reduceat(x[0], np.arange(0, len(x[0]), BLOCK_S)) for x in tl])
    sd = buckets.std(ddof=1) if len(buckets) > 1 else float("nan")
    res["sharpe_5min"] = float(buckets.mean() / sd) if sd and sd > 0 else float("nan")
    res["buckets"] = int(len(buckets))
    if n and boot:
        rng = np.random.default_rng(seed)
        lens = [len(x[0]) for x in tl]
        m, mb = [], []
        for _ in range(boot):
            idx = block_index(lens, BLOCK_S, rng)
            c = cnt[idx].sum()
            m.append(net[idx].sum() / c if c else np.nan)
            mb.append(bps[idx].sum() / c if c else np.nan)
        m, mb = np.asarray(m), np.asarray(mb)
        res["empty_resamples"] = int(np.isnan(m).sum())
        res["net_per_trade_ci"] = tuple(float(v) for v in np.percentile(m[~np.isnan(m)], [2.5, 97.5]))
        res["net_bps_ci"] = tuple(float(v) for v in np.percentile(mb[~np.isnan(mb)], [2.5, 97.5]))
    else:
        res["net_per_trade_ci"] = res["net_bps_ci"] = (float("nan"), float("nan"))
        res["empty_resamples"] = 0
    return res


def choose_theta(net_by_theta: dict[float, float]) -> float:
    """Highest net P&L; ties go to the smaller theta (fixed before the validation runs)."""
    best = max(net_by_theta.values())
    return min(t for t, v in net_by_theta.items() if v == best)


def main() -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("signals")
    s.add_argument("--train", nargs="+", required=True)
    s.add_argument("--val")
    s.add_argument("--day", required=True)
    s.add_argument("--w", type=int, required=True)
    s.add_argument("--out", required=True)
    p = sub.add_parser("pnl")
    p.add_argument("trades", nargs="+")
    p.add_argument("--grids", nargs="+", required=True)
    p.add_argument("--boot", type=int, default=2000)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--audits", nargs="+", help="OMS audit logs, one per trades file, to cross-check")
    p.add_argument("--out")
    a = ap.parse_args()
    if a.cmd == "signals":
        rows, models, c, D = signals(a.train, a.val, a.day, a.w)
        with open(a.out, "w", newline="") as f:
            f.write("symbol,t,yhat,c\n")
            for sym, t, y, cc in rows:
                f.write(f"{sym},{t},{y:.17g},{cc:.17g}\n")
        meta = a.out.rsplit(".", 1)[0] + "_model.txt"
        with open(meta, "w") as f:
            f.write(f"fit={a.train + ([a.val] if a.val else [])} h={H} w={a.w} day={a.day}\n")
            for sym in sorted(models):
                m = models[sym]
                n_sym = sum(r[0] == sym for r in rows)
                f.write(f"{sym}: a={m['a']:.6g} b={m['b']:.6g} ybar={m['ybar']:.6g} D={D[sym]:.6g} c={c[sym]:.6g} "
                        f"candidates(|yhat|>0.5c)={n_sym} "
                        + " ".join(f"theta{th}={sum(r[0] == sym and abs(r[2]) > th * r[3] for r in rows)}"
                                   for th in THETAS) + "\n")
        print(open(meta).read(), end="")
        return 0
    if len(a.trades) != len(a.grids):
        print("one grid per trades file", file=sys.stderr)
        return 2
    days = [load_trades(t) for t in a.trades]
    mism = sum(check_signal_quotes(d, g) for d, g in zip(days, a.grids))
    audit_diff = []
    if a.audits:
        for t, au in zip(a.trades, a.audits, strict=True):
            audit_diff += audit_check(t, au)
    r = summary(days, a.boot, a.seed)
    lines = [f"files={[os.path.basename(t) for t in a.trades]} B={a.boot} seed={a.seed}",
             f"trades={r['trades']} gross=${r['gross']:.2f} fees=${r['fees']:.2f} net=${r['net']:.2f}",
             f"net per trade=${r['net_per_trade']:.4f} [{r['net_per_trade_ci'][0]:.4f}, {r['net_per_trade_ci'][1]:.4f}]"
             f"  ({r['net_bps_per_trade']:.3f} bps [{r['net_bps_ci'][0]:.3f}, {r['net_bps_ci'][1]:.3f}])",
             f"exits retried={r['retried_share']:.4f} stranded trades={r['stranded_trades']} "
             f"(P&L at the mark ${r['stranded_pnl']:.2f}, unmarked {r['unmarked']})",
             f"intraday Sharpe (5-min buckets, not annualised)={r['sharpe_5min']:.3f} over {r['buckets']} buckets; "
             f"empty bootstrap resamples={r['empty_resamples']}",
             f"decision quotes differing from the grid: {mism}"]
    if a.audits:
        lines.append(f"audit-log cross-check: {len(audit_diff)} differences" + "".join(f"\n   {d}" for d in audit_diff[:10]))
    text = "\n".join(lines) + "\n"
    print(text, end="")
    if a.out:
        open(a.out, "w").write(text)
    return 0 if mism == 0 and not audit_diff else 1


if __name__ == "__main__":
    sys.exit(main())
