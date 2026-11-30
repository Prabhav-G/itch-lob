import json
import os
import subprocess
from pathlib import Path

import pytest

from lobref import ref_book, synth_book
from lobref.ref_book import RefBook

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "build" / os.environ.get("LOB_BUILD", "release")
TOPN = BUILD / "book_topn"


# ---------------- semantics of the reference book itself ----------------

def test_add_levels_and_top():
    b = RefBook()
    b.add(1, 1, b"B", 100, 1000)
    b.add(1, 2, b"B", 50, 1001)
    b.add(1, 3, b"B", 10, 1001)
    b.add(1, 4, b"S", 70, 1005)
    bids, asks = b.books[1]
    assert bids.top()[:6] == [1001, 60, 2, 1000, 100, 1]
    assert asks.top()[:3] == [1005, 70, 1]
    assert len(bids.top()) == 15 and bids.top()[6:] == [0] * 9


def test_partial_and_full_execution_and_cancel():
    b = RefBook()
    b.add(1, 1, b"S", 100, 2000)
    b.reduce(1, 1, 30, True)
    assert b.orders[1][3] == 70 and b.books[1][1].levels[2000] == [70, 1]
    b.reduce(1, 1, 70, True)  # exact remainder removes the order and the level
    assert 1 not in b.orders and b.books[1][1].prices == []
    b.add(1, 2, b"B", 10, 500)
    b.reduce(1, 2, 4, False)
    assert b.books[1][0].levels[500] == [6, 1]
    assert b.chain[1][2] == 100  # executed shares (E/C only, not X)


def test_replace_moves_order_keeps_side_and_symbol():
    b = RefBook()
    b.add(3, 1, b"S", 100, 900)
    b.replace(3, 1, 11, 80, 901)
    assert 1 not in b.orders and b.orders[11] == [3, False, 901, 80]
    assert 900 not in b.books[3][1].levels and b.books[3][1].levels[901] == [80, 1]


def test_anomalies_counted_and_clamped():
    b = RefBook()
    b.reduce(1, 99, 5, True)
    b.delete(1, 98)
    b.replace(1, 97, 96, 1, 1)
    assert b.anomalies["unknown_ref"] == 3
    b.add(1, 1, b"B", 10, 100)
    b.add(1, 1, b"B", 10, 100)
    assert b.anomalies["duplicate_ref"] == 1
    b.reduce(1, 1, 11, True)
    assert b.anomalies["over_execute"] == 1 and not b.orders
    assert b.chain[1][2] == 10  # clamped
    b.add(1, 2, b"Z", 10, 100)
    assert b.anomalies["bad_side"] == 1 and not b.orders


# ---------------- C++ book_topn vs Python reference ----------------

def _cpp(path, out, impl):
    res = subprocess.run([str(TOPN), str(path), "--json", str(out), "--impl", impl],
                         capture_output=True, text=True)
    if res.returncode != 0:
        pytest.fail(f"book_topn exited {res.returncode}\n{res.stderr}\n{res.stdout}")
    return json.loads(out.read_text())


def _py(path, out, workers):
    ref_book.main([str(path), "--json", str(out), "--workers", str(workers)])
    return json.loads(out.read_text())


@pytest.mark.skipif(not TOPN.exists(), reason="C++ book_topn not built")
@pytest.mark.parametrize("seed,anomalies", [(s, a) for s in range(1, 9) for a in (False, True)])
def test_cpp_matches_python_reference(tmp_path, seed, anomalies):
    p = tmp_path / "b.itch"
    p.write_bytes(synth_book.make(30_000, seed=seed, anomalies=anomalies))
    py = _py(p, tmp_path / "py.json", workers=3)
    for impl in ("std", "vec"):
        cpp = _cpp(p, tmp_path / f"{impl}.json", impl)
        assert cpp == py, impl
    assert int(py["updates"]) > 20_000
    if anomalies:
        assert sum(int(v) for v in py["anomalies"].values()) > 0


@pytest.mark.skipif(not TOPN.exists(), reason="C++ book_topn not built")
def test_differential_detects_a_divergence(tmp_path, monkeypatch):
    """The comparison must be able to FAIL: break one rule in the Python book
    (fully executed orders never leave the book) and the chains must differ."""
    p = tmp_path / "b.itch"
    p.write_bytes(synth_book.make(5_000, seed=42))
    cpp = _cpp(p, tmp_path / "c.json", "std")

    def broken_reduce(self, loc, ref, qty, execution):
        o = self.orders.get(ref)
        if o is None:
            self.anomalies["unknown_ref"] += 1
            return
        qty = min(qty, o[3] - 1) if o[3] > 1 else 0  # never lets shares reach 0
        o[3] -= qty
        bids, asks = self.books[o[0]]
        (bids if o[1] else asks).reduce(o[2], qty, False)

    monkeypatch.setattr(RefBook, "reduce", broken_reduce)
    broken = ref_book.run_partition(str(p), 1, 0)
    py_hashes = {str(l): f"{c[1]:016x}" for l, c in broken["chain"].items()}
    cpp_hashes = {l: v[1] for l, v in cpp["by_locate"].items()}
    assert py_hashes != cpp_hashes
