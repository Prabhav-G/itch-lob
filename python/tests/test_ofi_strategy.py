"""M5 step 5.4 analysis: per-trade P&L with fees and stranded shares (hand-computed),
the per-trade mean and its bootstrap, the intraday Sharpe, theta choice, and the signal threshold."""
import numpy as np
import pytest

from lobref.ofi_strategy import THETAS, choose_theta, signals, summary, trade_pnl


def row(**k):
    r = {"symbol": "AAPL", "side": "B", "t_ns": str(36_000 * 10**9), "entry_filled": "100",
         "entry_notional": str(100 * 2_000_000), "exit_notional": str(100 * 2_000_100), "exit_passive": "0",
         "exit_aggressive": "100", "exit_attempts": "1", "stranded": "0", "mark_bid": "0", "mark_ask": "0",
         "sig_bid": "1999900", "sig_ask": "2000000"}
    r.update({a: str(b) for a, b in k.items()})
    return r


def test_long_aggressive_round_trip():
    p = trade_pnl(row())  # buy 100 @ $200.00, sell 100 @ $200.01
    assert p["gross"] == pytest.approx(1.00)
    assert p["fees"] == pytest.approx(-0.0030 * 200)
    assert p["net"] == pytest.approx(0.40)
    assert p["net_bps"] == pytest.approx(0.40 / 20_000 * 1e4)
    assert p["t"] == 36_000


def test_short_and_passive_exit_rebates_by_tape():
    # sell 100 @ $200.01, buy back 100 @ $200.00 passively: gross +$1, fee 0.30 take, rebate on 100
    r = row(side="S", entry_notional=100 * 2_000_100, exit_notional=100 * 2_000_000, exit_passive=100,
            exit_aggressive=0)
    assert trade_pnl(r)["gross"] == pytest.approx(1.00)
    assert trade_pnl(r)["fees"] == pytest.approx(-0.30 + 0.13)            # Tape C
    assert trade_pnl({**r, "symbol": "SPY"})["fees"] == pytest.approx(-0.30 + 0.18)  # Tape B


def test_stranded_shares_marked_at_the_mid():
    # long 100 @ $200.00; 60 exited @ $199.90; 40 stranded with quote 199.80 / 200.00 (mid 199.90)
    r = row(exit_notional=60 * 1_999_000, exit_aggressive=60, stranded=40, mark_bid=1_998_000, mark_ask=2_000_000,
            exit_attempts=11)
    p = trade_pnl(r)
    assert p["gross"] == pytest.approx(-10.00)
    assert p["stranded_pnl"] == pytest.approx(40 * (199.90 - 200.00))
    assert p["fees"] == pytest.approx(-0.0030 * 160)
    assert p["retried"] and not p["unmarked"]
    # one-sided mark uses the side that exists; no quote at all is flagged
    assert trade_pnl({**r, "mark_bid": 0})["stranded_pnl"] == pytest.approx(0.0)
    assert trade_pnl({**r, "mark_bid": 0, "mark_ask": 0})["unmarked"]


def test_no_fill_is_not_a_trade():
    assert trade_pnl(row(entry_filled=0, entry_notional=0)) == {}


def tr(t, net, bps=1.0):
    return {"t": t, "net": net, "net_bps": bps, "gross": net, "fees": 0.0, "retried": False, "stranded": 0,
            "stranded_pnl": 0.0, "unmarked": False}


def test_summary_mean_bootstrap_and_sharpe():
    win = (0, 1210)  # decision seconds 0..1200: 1201 points, 5 buckets of 300 (last one partial)
    day = [tr(10, 1.0), tr(20, 3.0), tr(700, -2.0)]
    r = summary([day], boot=200, seed=1, window=win)
    assert r["trades"] == 3 and r["net"] == pytest.approx(2.0) and r["net_per_trade"] == pytest.approx(2 / 3)
    # the CI recomputed by hand from the same seeded block draws: resampled mean = sum net / count
    from lobref.ofi_predict import block_index
    net = np.zeros(1201); cnt = np.zeros(1201)
    for t in day:
        net[t["t"]] += t["net"]; cnt[t["t"]] += 1
    rng = np.random.default_rng(1)
    ms = []
    for _ in range(200):
        i = block_index([1201], 300, rng)
        ms.append(net[i].sum() / cnt[i].sum() if cnt[i].sum() else np.nan)
    ms = np.array(ms)
    assert r["empty_resamples"] == int(np.isnan(ms).sum())
    assert r["net_per_trade_ci"] == pytest.approx(tuple(np.percentile(ms[~np.isnan(ms)], [2.5, 97.5])))
    assert -2.0 <= r["net_per_trade_ci"][0] <= r["net_per_trade_ci"][1] <= 3.0
    b = np.array([4.0, 0.0, -2.0, 0.0, 0.0])
    assert r["buckets"] == 5
    assert r["sharpe_5min"] == pytest.approx(b.mean() / b.std(ddof=1))
    with pytest.raises(ValueError):
        summary([[tr(1205, 1.0)]], boot=0, window=win)  # decision outside the signal window


def test_choose_theta_highest_net_ties_to_smaller():
    assert choose_theta({0.5: -5.0, 1.0: 2.0, 1.5: 1.0, 2.0: 2.0}) == 1.0
    assert choose_theta({0.5: -1.0, 1.0: 0.0, 1.5: 0.0, 2.0: 0.0}) == 1.0
    assert choose_theta({0.5: -1.0, 1.0: -3.0, 1.5: -2.0, 2.0: -0.5}) == 2.0


def write_grid(path, rows):
    with open(path, "w") as f:
        f.write("symbol,t,bid,ask,bid_sh,ask_sh,ofi,events,invalid,depth_ns,valid_ns\n")
        for s, t, b, a, o in rows:
            f.write(f"{s},{t},{b},{a},10,10,{o},0,0,{10 * 10**9},{10**9}\n")


def test_signals_threshold_and_cost(tmp_path):
    # one symbol, window (100, 140): spread always 2 ticks -> c = 2.6; mid follows OFI exactly
    rng = np.random.default_rng(5)
    def grid(name, seed_ofi):
        rows, mid = [], 10_000
        for t in range(40, 160):
            o = int(seed_ofi[t])
            mid += o  # 1 tick of mid per unit OFI, in ticks
            rows.append(("X", t, (mid - 1) * 100, (mid + 1) * 100, o))
        p = tmp_path / name
        write_grid(p, rows)
        return str(p)
    tr1 = grid("a.csv", rng.integers(-3, 4, 200))
    tr2 = grid("b.csv", rng.integers(-3, 4, 200))
    day = grid("d.csv", rng.integers(-3, 4, 200))
    rows, models, c, D = signals([tr1, tr2], None, day, 1, window=(100, 140))
    assert c["X"] == pytest.approx(2.6)
    assert D["X"] == pytest.approx(10.0)
    ts = [r[1] for r in rows]
    assert all(100 <= t <= 130 for t in ts)  # t + 10 inside the window
    assert all(abs(r[2]) > min(THETAS) * 2.6 for r in rows)


def test_signals_are_exactly_the_points_above_half_c(tmp_path):
    from lobref.ofi_predict import load_days, points
    rng = np.random.default_rng(9)
    def grid(name):
        # the mid responds over the next second to this second's OFI, plus noise:
        # forecasts then spread across the 0.5c..1c band
        rows, mid = [], 10_000
        o = rng.integers(-4, 5, 200)
        for t in range(40, 160):
            mid += 3 * int(o[t - 1]) + int(rng.integers(-2, 3))
            rows.append(("X", t, (mid - 15) * 100, (mid + 15) * 100, int(o[t])))  # 30-tick spread: c = 30.6
        p = tmp_path / name
        write_grid(p, rows)
        return str(p)
    a, b, d = grid("a.csv"), grid("b.csv"), grid("d.csv")
    rows, models, c, D = signals([a, b], None, d, 1, window=(100, 140))
    x, _, _ = points(load_days([d])["X"][0], D["X"], 10, 1, window=(100, 140))
    yhat = models["X"]["a"] + models["X"]["b"] * x
    expect = [100 + i for i, y in enumerate(yhat) if abs(y) > 0.5 * c["X"]]
    assert [r[1] for r in rows] == expect
    assert any(0.5 * c["X"] < abs(y) <= 1.0 * c["X"] for y in yhat), "the case must separate theta 0.5 from 1"
