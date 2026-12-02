"""The independent Python OFI reference (lobref.ofi_ref) on hand cases; the
full-data comparison with the C++ grid runs per day in scripts/filter_day.sh."""
from lobref.ofi_ref import SEC, cks, grid


def test_cks_event_cases():
    p = (100, 10, 102, 10)  # bid px, bid sh, ask px, ask sh
    assert cks(p, (100, 15, 102, 10)) == 5
    assert cks(p, (101, 7, 102, 10)) == 7
    assert cks(p, (99, 20, 102, 10)) == -10
    assert cks(p, (100, 10, 102, 4)) == 6
    assert cks(p, (100, 10, 101, 3)) == -3
    assert cks(p, (100, 10, 103, 8)) == 10


def test_grid_boundaries_and_depth():
    a, b, c = (100, 10, 102, 30), (100, 20, 102, 30), (101, 5, 102, 30)
    ch = [(8 * SEC + SEC // 2, a), (10 * SEC, b), (11 * SEC + SEC // 4, c)]
    rows = {r[0]: r for r in grid(ch, 10, 13)}
    t, state, ofi, events, invalid, depth, vns = rows[10]
    assert state == b and ofi == 10 and events == 1 and vns == SEC and depth == 20 * SEC
    assert rows[11][1] == b and rows[11][3] == 0
    assert rows[12][2] == 5 and rows[12][5] == 25 * SEC // 4 + 17.5 * SEC * 3 / 4
    assert rows[13][1] == c
