"""Cross-language check of the logged M4d runs (R-052): the Python checker
rebuilds every parent's fills from the C++ audit log, finds no over-committed
parent and no child outside its window or on the wrong side, and recomputes
the same summary costs that exec_run printed."""
import re
from pathlib import Path

import pytest

from lobref.exec_check import check

RUN = Path(__file__).resolve().parents[2] / "results" / "raw" / "m4d-20261130-222319"
NAMES = [f"{a}_{m}_lat{l}" for a in ("twap", "pov", "pa") for m in ("queue", "tradethrough", "touch")
         for l in (0, 1000000)]


@pytest.mark.skipif(not RUN.exists(), reason="logged M4d run not present")
@pytest.mark.parametrize("name", NAMES)
def test_logged_run_reconstructs(name):
    out = check(str(RUN / f"{name}.audit.bin.gz"), str(RUN / f"{name}.csv"))
    assert out["errors"] == []
    assert out["parents"] == 100
    summary = (RUN / f"{name}.txt").read_text()
    arr = float(re.search(r"cost_vs_arrival_mid_bps=(-?[\d.]+)", summary).group(1))
    vwap = float(re.search(r"cost_vs_interval_vwap_bps=(-?[\d.]+)", summary).group(1))
    filled = int(re.search(r" filled=(\d+)", summary).group(1))
    assert out["filled"] == filled
    assert out["cost_vs_arrival_mid_bps"] == pytest.approx(arr, abs=0.0005)
    assert out["cost_vs_interval_vwap_bps"] == pytest.approx(vwap, abs=0.0005)
