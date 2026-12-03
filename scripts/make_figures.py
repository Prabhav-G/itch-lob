"""Figures for the README, generated only from committed result files.

    cd python && uv run --group figures python ../scripts/make_figures.py

Writes docs/figures/:
  ofi_same_vs_next.png  left: R^2 of the same-interval regression of the 10 s mid change on OFI, per ticker-day
                        on the 5 train days (R-061); right: out-of-sample R^2 of the next 10 s mid change on
                        lagged OFI on the 2 test days, per ticker and pooled, with 95% block-bootstrap CIs (R-066)
  algo_costs.png        cost vs interval VWAP and implementation shortfall for the four execution algorithms,
                        full day 2025-12-12, queue model, 0 latency, 95% CIs over parents (R-070)
"""
import csv
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
OUT = os.path.join(ROOT, "docs", "figures")
CONTEMP = os.path.join(ROOT, "results/raw/m5-contemporaneous/contemporaneous_ticker_days.csv")
TICKERS = os.path.join(ROOT, "config/m5_tickers.csv")
PREDICT = os.path.join(ROOT, "results/raw/m5-test/predict/primary_h10_precise.csv")  # scripts/m5_primary_precise.py
TCA = os.path.join(ROOT, "results/raw/m4d-20261203-005218/tca/tca_runs.csv")

plt.rcParams.update({"font.size": 9, "axes.spines.top": False, "axes.spines.right": False,
                     "savefig.dpi": 160, "savefig.bbox": "tight"})
TIER_COLOR = {"large": "#2c6fbb", "mid": "#d1820f", "small": "#3a9a5b"}


def tickers():
    rows = list(csv.DictReader(open(TICKERS)))
    return [r["symbol"] for r in rows], {r["symbol"]: r["tier"] for r in rows}


def ofi_figure():
    order, tier = tickers()
    r2 = {s: [] for s in order}
    for r in csv.DictReader(open(CONTEMP)):
        if r["delta_s"] == "10":
            r2[r["symbol"]].append(float(r["r2"]))
    assert all(len(v) == 5 for v in r2.values()), "expected 5 train days per ticker"
    oos = {r["group"]: (float(r["r2"]), float(r["r2_lo"]), float(r["r2_hi"])) for r in csv.DictReader(open(PREDICT))}
    assert set(order) <= set(oos) and "pooled" in oos, "primary_h10_precise.csv is missing rows"

    fig, (a, b) = plt.subplots(1, 2, figsize=(9.5, 3.4), gridspec_kw={"wspace": 0.32})
    x = range(len(order))
    for i, s in enumerate(order):
        c = TIER_COLOR[tier[s]]
        a.scatter([i] * 5, r2[s], s=12, color=c, alpha=0.55, linewidths=0)
        med = sorted(r2[s])[2]
        a.plot([i - 0.3, i + 0.3], [med, med], color=c, lw=2)
    a.set_xticks(list(x), order, rotation=45)
    a.set_ylim(0, 1)
    a.set_ylabel("R²")
    a.set_title("Same 10 s interval (train days)\nΔmid on OFI: dots = ticker-days, bar = median", fontsize=9)
    names = order + ["pooled"]
    for i, s in enumerate(names):
        est, lo, hi = oos[s]
        c = "black" if s == "pooled" else TIER_COLOR[tier[s]]
        b.errorbar(i, est * 1e4, yerr=[[(est - lo) * 1e4], [(hi - est) * 1e4]], fmt="o", ms=4, color=c, capsize=2)
    b.axhline(0, color="grey", lw=0.8)
    b.set_xticks(range(len(names)), names, rotation=45)
    b.set_ylabel("out-of-sample R² × 10⁴")
    b.set_title("Next 10 s (test days, out of sample)\nlagged OFI → Δmid, 95% CIs", fontsize=9)
    handles = [plt.Line2D([], [], color=c, marker="o", ls="", label=t) for t, c in TIER_COLOR.items()]
    a.legend(handles=handles, title="tick tier", frameon=False, loc="lower left", fontsize=8, title_fontsize=8)
    fig.savefig(os.path.join(OUT, "ofi_same_vs_next.png"))
    plt.close(fig)


def algo_figure():
    rows = {r["algo"]: r for r in csv.DictReader(open(TCA)) if r["model"] == "queue" and r["lat_ns"] == "0"}
    algos = ["twap", "pov", "pa", "vwap"]
    label = {"twap": "TWAP", "pov": "POV", "pa": "Passive-then-\naggressive", "vwap": "VWAP"}
    assert set(algos) <= set(rows)
    fig, axes = plt.subplots(1, 2, figsize=(9, 3.0), gridspec_kw={"wspace": 0.35})
    for ax, metric, title in ((axes[0], "vwap_bps", "Cost vs interval VWAP"),
                              (axes[1], "is_bps", "Implementation shortfall vs arrival mid")):
        for i, al in enumerate(algos):
            r = rows[al]
            est, lo, hi = float(r[metric]), float(r[metric + "_lo"]), float(r[metric + "_hi"])
            ax.errorbar(i, est, yerr=[[est - lo], [hi - est]], fmt="o", ms=5, capsize=3,
                        color="#2c6fbb" if al == "vwap" else "#555555")
        ax.axhline(0, color="grey", lw=0.8)
        ax.set_xticks(range(len(algos)), [label[a] for a in algos])
        ax.set_ylabel("bps (positive = paid more)")
        ax.set_title(title, fontsize=9)
    fig.suptitle("Execution algorithms, 2025-12-12, 100 parents, queue model, 0 latency (95% CIs over parents)",
                 fontsize=9, y=1.03)
    fig.savefig(os.path.join(OUT, "algo_costs.png"))
    plt.close(fig)


def main():
    os.makedirs(OUT, exist_ok=True)
    ofi_figure()
    algo_figure()
    print("wrote", ", ".join(sorted(os.listdir(OUT))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
