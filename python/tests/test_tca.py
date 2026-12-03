"""TCA (M4e): hand-computed per-parent costs, the exact decompositions, the
bootstrap against a closed form, and pairing."""
import math
import random
import statistics

import pytest

from lobref.tca import Bootstrap, ParentTca, paired, parent_metrics, weighted, wmean


def row(side="B", qty=100, filled_at_deadline=60, end_bid=1_000_900, end_ask=1_001_100, unquoted=0,
        qp=40 * 2_000_000, qa=20 * 2_000_100):
    # arrival $99.99 / $100.01 (mid $100.00); market 1000 shares for $100.05 avg over the window
    return {"id": "1", "symbol": "X", "side": side, "qty": str(qty), "status": "done",
            "arrival_bid": "999900", "arrival_ask": "1000100", "end_bid": str(end_bid), "end_ask": str(end_ask),
            "vol_start": "5000", "vol_end": "6000", "notional_start": "0", "notional_end": str(1000 * 1_000_500),
            "filled_at_deadline": str(filled_at_deadline), "quote_sum_passive": str(qp),
            "quote_sum_aggressive": str(qa), "unquoted_shares": str(unquoted)}


def fills(side="B"):
    # buy: 40 passive @ 99.99 (mid 100.00), 20 aggressive @ 100.01 (mid 100.005)
    # sell: 40 passive @ 100.01, 20 aggressive @ 99.99 against the same mids
    pp, ap = (999_900, 1_000_100) if side == "B" else (1_000_100, 999_900)
    return {"filled": 60, "fill_notional": 40 * pp + 20 * ap, "passive_shares": 40, "aggressive_shares": 20,
            "passive_notional": 40 * pp, "aggressive_notional": 20 * ap}


def test_buy_known_answer():
    v = parent_metrics(row(), fills()).values
    assert v["exec_bps"] == pytest.approx(-1 / 3)            # avg 99.996667 vs 100.00
    assert v["opp_bps"] == pytest.approx(4.0)                 # 40 sh x $0.10 / $10,000
    assert v["is_bps"] == pytest.approx(3.8)                  # (-$0.20 + $4.00) / $10,000
    assert v["spread_bps"] == pytest.approx(-0.5)             # (N - M) = -$0.30 over $6,000
    assert v["timing_bps"] == pytest.approx(1 / 6)            # avg mid 100.001667
    assert v["eff_spread_passive_bps"] == pytest.approx(-1.0)
    assert v["eff_spread_aggressive_bps"] == pytest.approx(0.5 / 1.00005)
    assert v["vwap_bps"] == pytest.approx((999_966.6667 - 1_000_500) / 1_000_500 * 1e4, abs=1e-6)
    assert v["fill_rate"] == pytest.approx(0.6)
    assert v["passive_share"] == pytest.approx(40 / 60)


def test_sell_mirrors_the_buy():
    # sell fills at the mirrored prices; the deadline mid falls by the same $0.10
    b = parent_metrics(row(), fills()).values
    s = parent_metrics(row(side="S", end_bid=998_900, end_ask=999_100, qa=20 * 1_999_900), fills("S")).values
    for m in ("exec_bps", "opp_bps", "is_bps", "spread_bps", "eff_spread_passive_bps"):
        assert s[m] == pytest.approx(b[m], abs=1e-9), m
    assert s["eff_spread_aggressive_bps"] == pytest.approx(0.5 / 0.99995)
    assert s["fill_rate"] == b["fill_rate"]


def test_decompositions_hold_exactly_on_random_parents():
    rng = random.Random(7)
    for _ in range(500):
        side = rng.choice("BS")
        q = rng.randint(1, 5000)
        f = rng.randint(1, q)
        fp = rng.randint(0, f)
        a_bid = rng.randint(10_000, 5_000_000)
        a_ask = a_bid + rng.randint(1, 500)
        mids = [rng.randint(a_bid - 5000, a_ask + 5000) for _ in range(2)]
        prices = [m + rng.randint(-300, 300) for m in mids]
        r = row(side=side, qty=q, filled_at_deadline=f, end_bid=a_bid + rng.randint(-900, 900),
                end_ask=a_ask + rng.randint(-900, 900) + 1000, qp=fp * 2 * mids[0], qa=(f - fp) * 2 * mids[1])
        fl = {"filled": f, "fill_notional": fp * prices[0] + (f - fp) * prices[1], "passive_shares": fp,
              "aggressive_shares": f - fp, "passive_notional": fp * prices[0],
              "aggressive_notional": (f - fp) * prices[1]}
        v = parent_metrics(r, fl).values
        assert v["exec_bps"] == pytest.approx(v["spread_bps"] + v["timing_bps"], abs=1e-9)
        assert v["is_bps"] == pytest.approx(v["exec_bps"] * f / q + v["opp_bps"], abs=1e-9)


def test_undefined_cases_are_nan_not_zero():
    v = parent_metrics(row(unquoted=5), fills()).values
    assert math.isnan(v["spread_bps"]) and math.isnan(v["timing_bps"])
    assert math.isnan(v["eff_spread_passive_bps"])
    assert not math.isnan(v["exec_bps"])
    v = parent_metrics(row(end_bid=0), fills()).values  # one-sided deadline quote, 40 unfilled
    assert math.isnan(v["opp_bps"]) and math.isnan(v["is_bps"])
    full = fills()
    full.update(filled=100, passive_shares=80, passive_notional=80 * 999_900,
                fill_notional=80 * 999_900 + 20 * 1_000_100)
    v = parent_metrics(row(end_bid=0, qp=80 * 2_000_000), full).values  # fully filled: no end price needed
    assert v["opp_bps"] == 0.0 and not math.isnan(v["is_bps"])


def mk(values, qty=None, symbols=None):
    n = len(values)
    qty = qty or [100] * n
    symbols = symbols or [f"S{i}" for i in range(n)]
    return [ParentTca(i + 1, symbols[i], "B", qty[i], qty[i], 0, qty[i], qty[i], {"is_bps": values[i]})
            for i in range(n)]


def test_bootstrap_se_matches_the_closed_form_for_an_equal_weighted_mean():
    rng = random.Random(3)
    x = [rng.gauss(2.0, 5.0) for _ in range(100)]
    ps = mk(x)
    wx, ws = weighted(ps, "is_bps")
    assert wmean(wx, ws) == pytest.approx(statistics.fmean(x))
    lo, hi, se = Bootstrap(ps, 4000, 11).ci(wx, ws)
    # plug-in bootstrap SE of a mean: sd_pop / sqrt(n)
    expect = statistics.pstdev(x) / math.sqrt(len(x))
    assert se == pytest.approx(expect, rel=0.05)
    assert lo < statistics.fmean(x) < hi
    assert hi - lo == pytest.approx(2 * 1.96 * expect, rel=0.1)


def test_bootstrap_is_seeded_and_degenerate_on_constants():
    ps = mk([1.5] * 30, qty=[100 * (i + 1) for i in range(30)])
    wx, ws = weighted(ps, "is_bps")
    lo, hi, se = Bootstrap(ps, 500, 1).ci(wx, ws)
    assert lo == pytest.approx(1.5) and hi == pytest.approx(1.5) and se == pytest.approx(0, abs=1e-12)
    ps = mk([float(i) for i in range(30)])
    wx, ws = weighted(ps, "is_bps")
    assert Bootstrap(ps, 500, 9).ci(wx, ws) == Bootstrap(ps, 500, 9).ci(wx, ws)


def test_cluster_bootstrap_widens_when_parents_in_a_symbol_move_together():
    rng = random.Random(5)
    syms, vals = [], []
    for s in range(10):  # 10 symbols x 10 parents; a strong common symbol effect
        effect = rng.gauss(0, 10)
        for _ in range(10):
            syms.append(f"S{s}")
            vals.append(effect + rng.gauss(0, 1))
    ps = mk(vals, symbols=syms)
    wx, ws = weighted(ps, "is_bps")
    bs = Bootstrap(ps, 2000, 1)
    _, _, se_iid = bs.ci(wx, ws, "iid")
    lo, hi, _ = bs.ci(wx, ws, "cluster")
    ilo, ihi, _ = bs.ci(wx, ws, "iid")
    assert hi - lo > 2 * (ihi - ilo)


def test_cluster_resamples_are_whole_symbols():
    syms = [f"S{i % 7}" for i in range(40)]  # unequal group sizes (6 or 5)
    ps = mk([0.0] * 40, symbols=syms)
    groups = {s: sorted(i for i, x in enumerate(syms) if x == s) for s in set(syms)}
    bs = Bootstrap(ps, 300, 2)
    picked = set()
    for idx in bs.cluster:
        rest = sorted(idx)
        n_groups = 0
        while rest:
            g = groups[syms[rest[0]]]
            for j in g:  # each drawn symbol contributes all its parents, as a block
                rest.remove(j)
            n_groups += 1
            picked.add(syms[g[0]])
        assert n_groups == 7, "as many symbols drawn as there are symbols"
    assert len(picked) == 7


def test_paired_difference_of_identical_runs_is_zero_and_needs_the_same_parents():
    a = mk([1.0, 2.0, 3.0])
    b = mk([0.5, 2.5, 3.0])
    wx, ws = paired(a, b, "is_bps")
    assert wmean(wx, ws) == pytest.approx(0.0)
    wx, ws = paired(a, a, "is_bps")
    assert Bootstrap(a, 200, 1).ci(wx, ws)[:2] == (0.0, 0.0)
    with pytest.raises(AssertionError):
        paired(a, mk([1.0, 2.0, 3.0], qty=[100, 100, 200]), "is_bps")


# ---- the logged full-day runs (R-053) ----
import re  # noqa: E402
from pathlib import Path  # noqa: E402

from lobref.tca import analyse  # noqa: E402

RUN = Path(__file__).resolve().parents[2] / "results" / "raw" / "m4d-20261130-231150"


@pytest.fixture(scope="module")
def logged():
    if not (RUN / "determinism.txt").exists():
        pytest.skip("logged M4e input run not present")
    return analyse(str(RUN), boot=200, seed=1)


def test_logged_runs_agree_with_exec_run_and_decompose(logged):
    assert len(logged["runs"]) == 18
    for r in logged["runs"]:
        txt = (RUN / f"{r['algo']}_{r['model']}_lat{r['lat_ns']}.txt").read_text()
        arr = float(re.search(r"cost_vs_arrival_mid_bps=(-?[\d.]+)", txt).group(1))
        vwap = float(re.search(r"cost_vs_interval_vwap_bps=(-?[\d.]+)", txt).group(1))
        assert r["exec_bps"] == pytest.approx(arr, abs=0.0005)
        assert r["vwap_bps"] == pytest.approx(vwap, abs=0.0005)
        assert r["exec_bps"] == pytest.approx(r["spread_bps"] + r["timing_bps"], abs=1e-9)
        assert r["fill_rate"] == 1.0 and r["opp_bps"] == 0.0 and r["is_bps"] == pytest.approx(r["exec_bps"])
        assert r["spread_bps_n"] == 100, "every fill had a two-sided quote"


def test_vwap_runs_are_discovered_and_paired_with_twap_and_pov(tmp_path):
    from lobref.tca import RUN_RE, discover
    assert RUN_RE.match("vwap_queue_lat1000000").groups() == ("vwap", "queue", "1000000")
    assert RUN_RE.match("vwapx_queue_lat0") is None
    for n in ("vwap_touch_lat0", "twap_touch_lat0"):
        (tmp_path / f"{n}.csv").write_text("")
        (tmp_path / f"{n}.audit.bin.gz").write_bytes(b"")
    assert set(discover(str(tmp_path))) == {("vwap", "touch", 0), ("twap", "touch", 0)}
