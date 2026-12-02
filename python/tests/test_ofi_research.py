"""M5 regression helpers: OLS and its Newey-West t-statistic against a
sandwich formula written out separately, interval building, depth weighting."""
import math

import pytest

from lobref.ofi_research import intervals, mean_depth, ols


def test_ols_exact_line():
    xs = [0.0, 1.0, 2.0, 3.0, 4.0]
    f = ols(xs, [1 + 2 * x for x in xs], nw_lags=0)
    assert f["beta"] == pytest.approx(2) and f["alpha"] == pytest.approx(1) and f["r2"] == pytest.approx(1)


def test_newey_west_matches_the_sandwich_formula():
    xs = [0.3, -1.2, 2.5, 0.7, -0.4, 1.9, -2.2, 0.1, 1.1, -0.8]
    ys = [0.5, -0.9, 2.0, 1.2, -0.1, 1.0, -2.5, 0.6, 0.4, -1.3]
    L = 2
    f = ols(xs, ys, nw_lags=L)
    n = len(xs)
    # sandwich for the slope of a regression with intercept: Var(b) = S / Sxx^2,
    # S = sum_{i,j} w(|i-j|) z_i z_j, z_i = (x_i - xbar) u_i, Bartlett weights
    xbar = sum(xs) / n
    b = f["beta"]
    a = f["alpha"]
    z = [(x - xbar) * (y - a - b * x) for x, y in zip(xs, ys)]
    S = 0.0
    for i in range(n):
        for j in range(n):
            lag = abs(i - j)
            if lag <= L:
                S += (1 - lag / (L + 1)) * z[i] * z[j]
    sxx = sum((x - xbar) ** 2 for x in xs)
    assert f["t_nw"] == pytest.approx(b / (math.sqrt(S) / sxx))


def grid(mids, ofis, t0=100):
    n = len(mids)
    return {"t": list(range(t0, t0 + n)), "mid": mids, "ofi": ofis, "depth_ns": [10e9] * n, "valid_ns": [10**9] * n}


def test_intervals_sum_ofi_after_the_start_and_drop_invalid_mids():
    x = grid([10.0, 10.5, 11.0, None, 12.0, 12.5, 13.0], [9, 1, 2, 3, 4, 5, 6])
    pts, dropped = intervals(x, 2, window=(100, 106))
    # (100,102]: ofi rows 101,102 = 1+2, dmid 11-10; (102,104]: start ok, mid at 104 ok -> 3+4, 12-11;
    # (104,106]: 5+6, 13-12
    assert pts == [(3, 1.0), (7, 1.0), (11, 1.0)] and dropped == 0
    pts, dropped = intervals(x, 3, window=(100, 106))
    # (100,103]: end mid invalid -> dropped; (103,106]: start invalid -> dropped
    assert pts == [] and dropped == 2


def test_mean_depth_is_time_weighted_inside_the_window():
    g = {"X": {"t": [1, 2, 3], "depth_ns": [5e9, 30e9, 99e9], "valid_ns": [10**9, 10**9, 10**9]}}
    assert mean_depth([g], window=(0, 2)) == {"X": pytest.approx(17.5)}
