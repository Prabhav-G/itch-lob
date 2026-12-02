"""Independent reference for the C++ per-second OFI grid (cpp/apps/ofi_grid.cpp).

Shares no code with the C++. Books come from lobref.ref_book's RefBook (the
M3 reference book); the best quote is read after every book message. Then,
per symbol, from the list of (timestamp, quote) changes:
  - the state at second t is the last change with timestamp <= t (bisect)
  - OFI(t) sums the CKS event over changes with timestamp in (t-1 s, t]
  - depth_ns(t) integrates (qb + qa) / 2 exactly over the valid time in (t-1 s, t]
and compares every row and column with the C++ CSV.

    python -m lobref.ofi_ref <filtered ITCH file> <ofi_grid csv> --symbols A,B [--first-s N --last-s N]
"""
from __future__ import annotations

import argparse
import bisect
import csv
import mmap
import struct
import sys
from fractions import Fraction

from lobref.ref_book import RefBook, _ADD, _EXEC, _Q, _REPL

SEC = 1_000_000_000


def ts_of(buf, p: int) -> int:
    # header: type(1) locate(2) tracking(2) timestamp(6, big-endian)
    return int.from_bytes(buf[p + 5:p + 11], "big")


def quote(book: RefBook, loc: int):
    b = book.books.get(loc)
    if b is None:
        return (0, 0, 0, 0)
    bids, asks = b
    bp = bids.prices[-1] if bids.prices else 0
    ap = asks.prices[0] if asks.prices else 0
    return (bp, bids.levels[bp][0] if bp else 0, ap, asks.levels[ap][0] if ap else 0)


def valid(q) -> bool:
    return q[0] != 0 and q[2] != 0 and q[2] > q[0]


def cks(p, c) -> int:
    # bid term
    e = 0
    if c[0] >= p[0]:
        e += c[1]
    if c[0] <= p[0]:
        e -= p[1]
    # ask term
    if c[2] <= p[2]:
        e -= c[3]
    if c[2] >= p[2]:
        e += p[3]
    return e


def changes(path: str, symbols: set[str]):
    """Per symbol: list of (ts, quote) after every message that changed the best quote."""
    book = RefBook()
    names: dict[int, str] = {}
    last: dict[int, tuple] = {}
    out: dict[str, list] = {}
    with open(path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as buf:
        off, size = 0, len(buf)
        while off + 2 <= size:
            n = (buf[off] << 8) | buf[off + 1]
            p = off + 2
            off = p + n
            t = buf[p]
            loc = (buf[p + 1] << 8) | buf[p + 2]
            if t == 0x52:  # R: stock directory
                s = bytes(buf[p + 11:p + 19]).decode().rstrip()
                if s in symbols:
                    names[loc] = s
                    out[s] = []
                    last[loc] = (0, 0, 0, 0)
                continue
            if loc not in names:
                continue
            if t == 0x41 or t == 0x46:
                ref, side, shares, _stock, price = _ADD.unpack_from(buf, p + 11)
                book.add(loc, ref, side, shares, price)
            elif t == 0x45 or t == 0x43:
                ref, qty = _EXEC.unpack_from(buf, p + 11)
                book.reduce(loc, ref, qty, True)
            elif t == 0x58:
                ref, qty = _EXEC.unpack_from(buf, p + 11)
                book.reduce(loc, ref, qty, False)
            elif t == 0x44:
                book.delete(loc, _Q(buf, p + 11)[0])
            elif t == 0x55:
                old, new, shares, price = _REPL.unpack_from(buf, p + 11)
                book.replace(loc, old, new, shares, price)
            else:
                continue
            q = quote(book, loc)
            if q != last[loc]:
                out[names[loc]].append((ts_of(buf, p), q))
                last[loc] = q
    return out, book.anomalies


def grid(ch: list, first_s: int, last_s: int) -> list[tuple]:
    ts = [c[0] for c in ch]
    rows = []
    for t in range(first_s, last_s + 1):
        hi = t * SEC
        lo = hi - SEC
        k = bisect.bisect_right(ts, hi) - 1
        state = ch[k][1] if k >= 0 else (0, 0, 0, 0)
        # events in (lo, hi]
        a, b = bisect.bisect_right(ts, lo), bisect.bisect_right(ts, hi)
        ofi = events = invalid = 0
        for i in range(a, b):
            prev = ch[i - 1][1] if i > 0 else (0, 0, 0, 0)
            cur = ch[i][1]
            events += 1
            if valid(prev) and valid(cur):
                ofi += cks(prev, cur)
            else:
                invalid += 1
        # depth integral over (lo, hi]: piecewise-constant quote
        depth2 = 0  # 2 x depth x ns, exact integer
        vns = 0
        j = bisect.bisect_right(ts, lo) - 1  # quote in force just after lo
        seg_start = lo
        while True:
            q = ch[j][1] if j >= 0 else (0, 0, 0, 0)
            nxt = ts[j + 1] if j + 1 < len(ts) else None
            seg_end = hi if nxt is None or nxt > hi else nxt
            if seg_end > seg_start and valid(q):
                vns += seg_end - seg_start
                depth2 += (q[1] + q[3]) * (seg_end - seg_start)
            if nxt is None or nxt >= hi:
                break
            seg_start = max(seg_start, nxt)
            j += 1
        rows.append((t, state, ofi, events, invalid, Fraction(depth2, 2), vns))
    return rows


def compare(path: str, csv_path: str, symbols: set[str], first_s: int, last_s: int) -> dict:
    ch, anomalies = changes(path, symbols)
    cpp: dict[tuple[str, int], dict] = {(r["symbol"], int(r["t"])): r for r in csv.DictReader(open(csv_path))}
    mism = []
    n = 0
    for s in sorted(symbols):
        for (t, q, ofi, ev, inv, depth, vns) in grid(ch[s], first_s, last_s):
            r = cpp.get((s, t))
            n += 1
            if r is None:
                mism.append(f"{s} {t}: missing in C++ csv")
                continue
            exp = {"bid": q[0], "bid_sh": q[1], "ask": q[2], "ask_sh": q[3], "ofi": ofi, "events": ev,
                   "invalid": inv, "valid_ns": vns}
            for k, v in exp.items():
                if int(r[k]) != v:
                    mism.append(f"{s} {t} {k}: cpp={r[k]} py={v}")
            if abs(int(r["depth_ns"]) - depth) > 1:  # C++ prints a double rounded to an integer
                mism.append(f"{s} {t} depth_ns: cpp={r['depth_ns']} py={float(depth)}")
    return {"rows": n, "cpp_rows": len(cpp), "mismatches": mism, "anomalies": anomalies,
            "changes": {s: len(v) for s, v in ch.items()}}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("itch")
    ap.add_argument("csv")
    ap.add_argument("--symbols", required=True)
    ap.add_argument("--first-s", type=int, default=34201)
    ap.add_argument("--last-s", type=int, default=57600)
    a = ap.parse_args()
    out = compare(a.itch, a.csv, set(a.symbols.split(",")), a.first_s, a.last_s)
    print(f"rows compared={out['rows']} cpp_rows={out['cpp_rows']} mismatches={len(out['mismatches'])} "
          f"ref_book_anomalies={sum(out['anomalies'].values())} quote_changes={out['changes']}")
    for m in out["mismatches"][:20]:
        print("  ", m)
    return 1 if out["mismatches"] or out["rows"] != out["cpp_rows"] else 0


if __name__ == "__main__":
    sys.exit(main())
