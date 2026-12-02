"""M5 step 5.3 helpers: sample construction, Campbell-Thompson OOS R^2, Spearman with ties,
hit rate, choice of w, the moving-block resample and the CHOICES.md parser."""
import math

import numpy as np
import pytest

from lobref.ofi_predict import (Scored, Series, block_index, choose, fit, metrics, parse_choices, points,
                                rank_avg, spearman)


def series(mids, ofis, t0=100):
    return Series({"t": list(range(t0, t0 + len(mids))), "mid": mids, "ofi": ofis})


def test_points_by_hand():
    # rows t = 100..109; window (103, 106), h = 2, w = 3: t in 103..104
    mids = [10, 11, 12, 13, 14, 15.5, 17, 18, None, 20]
    ofis = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
    s = series(mids, ofis)
    x, y, ok = points(s, D=2.0, h=2, w=3, window=(103, 106))
    # t=103: OFI over rows 101..103 = 2+3+4 = 9 -> 4.5; y = mid(105) - mid(103) = 2.5
    # t=104: OFI over rows 102..104 = 12 -> 6.0;    y = mid(106) - mid(104) = 3
    assert x.tolist() == [4.5, 6.0] and y.tolist() == [2.5, 3.0] and ok.tolist() == [True, True]
    x, y, ok = points(s, D=1.0, h=2, w=1, window=(105, 108))  # t=105,106; t+h=108 has no mid at t=106
    assert ok.tolist() == [True, False] and y.tolist() == [2.5, 0.0]  # mid(107) - mid(105)
    with pytest.raises(ValueError):
        points(s, D=1.0, h=2, w=4, window=(103, 106))  # lookback reaches before the first row


def test_oos_r2_uses_the_fitting_sample_mean():
    model = {"a": 0.0, "b": 1.0, "ybar": 1.0}
    s = series([0, 0, 1, 1, 3], [0, 1, 1, 1, 2])  # t=100..104
    # window (101, 103), h=1, w=1: t=101..102: x = ofi(t) = 1,1 ; y = mid(t+1)-mid(t) = 1, 0
    sc = Scored([s], 1.0, 1, 1, model, window=(101, 103))
    assert sc.yhat.tolist() == [1.0, 1.0] and sc.y.tolist() == [1.0, 0.0]
    m = metrics([sc])
    # sum (y - yhat)^2 = 0 + 1 = 1 ; sum (y - ybar_fit)^2 = 0 + 1 = 1 -> R2 = 0
    # (with the test-sample mean 0.5 the denominator would be 0.5 and R2 = -1)
    assert m["r2"] == pytest.approx(0.0)
    # hit: eligible = y != 0 and yhat != 0 -> only the first point, a hit
    assert m["hit"] == 1.0


def test_pooled_r2_pools_sums_not_ratios():
    m1 = {"a": 0.0, "b": 0.0, "ybar": 0.0}
    # samples are t with t + h inside the window
    a = Scored([series([0, 1, 2, 3], [0, 0, 0, 0])], 1.0, 1, 1, m1, window=(101, 102))  # t=101: y=1; e2=1, d2=1
    b = Scored([series([0, 0, 2, 2, 2], [0, 0, 1, 0, 0])], 1.0, 1, 1, {"a": 0.0, "b": 1.0, "ybar": 0.0},
               window=(101, 103))  # t=101: x=0, y=2 -> e2=4, d2=4 ; t=102: x=1, y=0 -> e2=1, d2=0
    assert metrics([a])["r2"] == pytest.approx(0.0)
    assert metrics([b])["r2"] == pytest.approx(1 - 5 / 4)
    # pooled sums: 1 - 6/5; averaging the two ratios would give -0.125
    assert metrics([a, b])["r2"] == pytest.approx(1 - (1 + 5) / (1 + 4))


def test_fit_matches_closed_form():
    x = np.array([0.0, 1.0, 2.0, 3.0])
    y = np.array([1.0, 3.0, 2.0, 6.0])
    f = fit(x, y)
    # b = Sxy / Sxx = (−1.5·−2 + −0.5·0 + 0.5·−1 + 1.5·3) / 5 = 7/5
    assert f["b"] == pytest.approx(1.4) and f["a"] == pytest.approx(3 - 1.4 * 1.5) and f["ybar"] == 3


def test_ranks_and_spearman_with_ties():
    assert rank_avg(np.array([10.0, 20.0, 10.0, 30.0])).tolist() == [1.5, 3.0, 1.5, 4.0]
    a = np.array([1.0, 2.0, 2.0, 3.0, 5.0])
    b = np.array([0.0, 0.0, 1.0, 1.0, 4.0])
    ra, rb = [1, 2.5, 2.5, 4, 5], [1.5, 1.5, 3.5, 3.5, 5]
    ma, mb = sum(ra) / 5, sum(rb) / 5
    num = sum((p - ma) * (q - mb) for p, q in zip(ra, rb))
    den = math.sqrt(sum((p - ma) ** 2 for p in ra) * sum((q - mb) ** 2 for q in rb))
    assert spearman(a, b) == pytest.approx(num / den)
    assert spearman(a, -a) == pytest.approx(-1.0)
    assert math.isnan(spearman(a, np.zeros(5)))


def test_block_index_structure():
    rng = np.random.default_rng(3)
    idx = block_index([1000, 700], 300, rng)
    assert len(idx) == 1700
    d1, d2 = idx[:1000], idx[1000:]
    assert d1.min() >= 0 and d1.max() < 1000 and d2.min() >= 1000 and d2.max() < 1700  # within each day
    for day, start in ((d1, 0), (d2, 1000)):
        for k in range(0, len(day), 300):
            blk = day[k:k + 300]
            assert np.all(np.diff(blk) == 1)  # consecutive points
    with pytest.raises(ValueError):
        block_index([200], 300, rng)


def test_choose_finds_the_lookback_that_generated_the_data():
    rng = np.random.default_rng(7)

    def day(n=1200):
        ofi = rng.integers(-50, 51, size=n).astype(float)
        cum = np.cumsum(ofi)
        # mid change over (t, t+1] = 0.02 x OFI over (t-5, t] + noise; the target at h=1 depends on w=5
        mid = np.zeros(n)
        for t in range(5, n - 1):
            mid[t + 1] = mid[t] + 0.02 * (cum[t] - cum[t - 5]) + rng.normal(0, 0.3)
        return Series({"t": list(range(0, n)), "mid": mid.tolist(), "ofi": ofi.tolist()})

    win = (100, 1100)
    train = {"X": [day(), day()], "Y": [day(), day()]}
    val = {"X": [day()], "Y": [day()]}
    table, chosen = choose(train, val, {"X": 1.0, "Y": 1.0}, horizons=(1,), lookbacks=(1, 5, 10), window=win)
    assert chosen == {1: 5}
    r2 = {r["w"]: r["r2"] for r in table}
    assert r2[5] > r2[1] and r2[5] > r2[10]


def test_parse_choices(tmp_path):
    p = tmp_path / "CHOICES.md"
    p.write_text("# choices\n\nw_by_h: 1=5, 10=10, 60=30\n")
    assert parse_choices(str(p)) == {1: 5, 10: 10, 60: 30}
    p.write_text("w_by_h: 1=5, 10=7, 60=30\n")  # 7 is not a candidate lookback
    with pytest.raises(ValueError):
        parse_choices(str(p))
    p.write_text("nothing here\n")
    with pytest.raises(ValueError):
        parse_choices(str(p))


def test_bootstrap_shares_one_draw_and_keeps_the_model_fixed():
    from lobref.ofi_predict import bootstrap
    rng = np.random.default_rng(11)
    n = 900
    mids = np.cumsum(rng.normal(0, 1, n)).tolist()
    ofi = rng.integers(-5, 6, n).tolist()
    model = {"a": 0.1, "b": 0.3, "ybar": 0.05}
    win = (10, 800)
    x = Scored([series(mids, ofi, t0=0)], 1.0, 1, 1, model, window=win)
    y = Scored([series(mids, ofi, t0=0)], 1.0, 1, 1, model, window=win)  # identical symbol
    other = Scored([series(mids[::-1], ofi, t0=0)], 1.0, 1, 1, model, window=win)
    boot = bootstrap({"x": [x], "y": [y], "o": [other]}, x.day_len, 100, B=50, seed=1)
    # one draw per resample for every group: identical symbols give identical resampled metrics
    assert np.array_equal(boot["x"]["r2"], boot["y"]["r2"]) and np.array_equal(boot["x"]["ic"], boot["y"]["ic"])
    assert not np.array_equal(boot["x"]["r2"], boot["o"]["r2"])
    # same seed, same draws
    again = bootstrap({"x": [x]}, x.day_len, 100, B=50, seed=1)
    assert np.array_equal(again["x"]["r2"], boot["x"]["r2"])
    # a single block covering the whole day is the identity resample
    full = bootstrap({"x": [x]}, x.day_len, x.day_len[0], B=3, seed=1)
    assert full["x"]["r2"].tolist() == [metrics([x])["r2"]] * 3
