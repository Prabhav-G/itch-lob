"""Independent reference order book for Nasdaq TotalView-ITCH 5.0.

Deliberately simple and written separately from the C++ books (M3): plain
dicts and sorted lists, with no shared code or data structures. It produces a
per-symbol hash chain of the top 5 price levels after EVERY book-changing
message. The C++ tool `book_topn` produces the same chain, and the two must
match exactly (definition in docs/VERIFICATION.md, "Order book differential").

ITCH semantics (spec section 1.3, "Order Messages"):
  A/F  add an order (side B/S, shares, price) at the back of its level
  E    execute N shares of a resting order (at its price)
  C    execute N shares at a different price (book effect identical to E)
  X    cancel N shares
  D    delete the order
  U    replace: remove the original, add a new reference number at the new
       price and shares on the same side (time priority is lost)
  An order whose shares reach 0 via E/C/X leaves the book.
Anomalies are counted, never ignored: unknown reference, duplicate reference,
executing or cancelling more shares than resting (clamped to what rests), and
a side that is not B/S.

Usage:
    python lobref/ref_book.py <raw ITCH file> --json out.json [--workers N]
"""
from __future__ import annotations

import argparse
import bisect
import json
import mmap
import os
import struct
import sys
import time
from concurrent.futures import ProcessPoolExecutor

MASK = (1 << 64) - 1
FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3
DEPTH = 5

# Byte layouts (offsets after the 2-byte length prefix), from the spec tables.
_Q = struct.Struct(">Q").unpack_from
_I = struct.Struct(">I").unpack_from
_ADD = struct.Struct(">QcI8sI")      # A/F at offset 11: ref, side, shares, stock, price
_EXEC = struct.Struct(">QI")         # E/C/X at offset 11: ref, shares
_REPL = struct.Struct(">QQII")       # U at offset 11: old ref, new ref, shares, price


class Side:
    """One side of one symbol's book: price -> [shares, order_count], plus a
    sorted list of the prices present."""
    __slots__ = ("levels", "prices", "is_bid")

    def __init__(self, is_bid: bool):
        self.levels: dict[int, list[int]] = {}
        self.prices: list[int] = []  # ascending
        self.is_bid = is_bid

    def add(self, price: int, shares: int) -> None:
        lv = self.levels.get(price)
        if lv is None:
            self.levels[price] = [shares, 1]
            bisect.insort(self.prices, price)
        else:
            lv[0] += shares
            lv[1] += 1

    def reduce(self, price: int, shares: int, removes_order: bool) -> None:
        lv = self.levels[price]
        lv[0] -= shares
        if removes_order:
            lv[1] -= 1
            if lv[1] == 0:
                del self.levels[price]
                del self.prices[bisect.bisect_left(self.prices, price)]

    def top(self) -> list[int]:
        """[px, shares, count] for the best DEPTH levels, best first, padded with zeros."""
        if self.is_bid:
            best = self.prices[-1:-DEPTH - 1:-1]
        else:
            best = self.prices[:DEPTH]
        out = []
        for px in best:
            lv = self.levels[px]
            out += (px, lv[0], lv[1])
        out += [0] * (3 * DEPTH - len(out))
        return out


class RefBook:
    def __init__(self):
        self.orders: dict[int, list] = {}  # ref -> [locate, is_bid, price, shares]
        self.books: dict[int, tuple[Side, Side]] = {}
        self.chain: dict[int, list[int]] = {}  # locate -> [updates, hash, executed_shares]
        self.anomalies = {"unknown_ref": 0, "duplicate_ref": 0, "over_execute": 0,
                          "over_cancel": 0, "bad_side": 0}
        self.peak_live = 0

    def _book(self, loc: int) -> tuple[Side, Side]:
        b = self.books.get(loc)
        if b is None:
            b = (Side(True), Side(False))
            self.books[loc] = b
        return b

    def _insert(self, loc: int, ref: int, is_bid: bool, shares: int, price: int) -> None:
        if ref in self.orders:
            self.anomalies["duplicate_ref"] += 1
            return
        self.orders[ref] = [loc, is_bid, price, shares]
        bids, asks = self._book(loc)
        (bids if is_bid else asks).add(price, shares)
        if len(self.orders) > self.peak_live:
            self.peak_live = len(self.orders)

    def _remove(self, ref: int, o: list) -> None:
        loc, is_bid, price, shares = o
        bids, asks = self.books[loc]
        (bids if is_bid else asks).reduce(price, shares, True)
        del self.orders[ref]

    def add(self, loc, ref, side: bytes, shares, price):
        if side == b"B":
            self._insert(loc, ref, True, shares, price)
        elif side == b"S":
            self._insert(loc, ref, False, shares, price)
        else:
            self.anomalies["bad_side"] += 1

    def reduce(self, loc, ref, qty, execution: bool):
        o = self.orders.get(ref)
        if o is None:
            self.anomalies["unknown_ref"] += 1
            return
        if qty > o[3]:
            self.anomalies["over_execute" if execution else "over_cancel"] += 1
            qty = o[3]
        if execution:
            c = self.chain.get(loc)
            if c is None:
                c = self.chain[loc] = [0, FNV_OFFSET, 0]
            c[2] += qty
        if qty == o[3]:
            self._remove(ref, o)
        else:
            o[3] -= qty
            bids, asks = self.books[o[0]]
            (bids if o[1] else asks).reduce(o[2], qty, False)

    def delete(self, loc, ref):
        o = self.orders.get(ref)
        if o is None:
            self.anomalies["unknown_ref"] += 1
            return
        self._remove(ref, o)

    def replace(self, loc, old, new, shares, price):
        o = self.orders.get(old)
        if o is None:
            self.anomalies["unknown_ref"] += 1
            return
        o_loc, is_bid = o[0], o[1]
        self._remove(old, o)
        self._insert(o_loc, new, is_bid, shares, price)

    def fold(self, loc: int) -> None:
        """Hash the symbol's top DEPTH levels (bids then asks) into its chain."""
        c = self.chain.get(loc)
        if c is None:
            c = self.chain[loc] = [0, FNV_OFFSET, 0]
        bids, asks = self._book(loc)
        h = c[1]
        h = (h ^ loc) * FNV_PRIME & MASK
        for w in bids.top():
            h = (h ^ w) * FNV_PRIME & MASK
        for w in asks.top():
            h = (h ^ w) * FNV_PRIME & MASK
        c[1] = h
        c[0] += 1


def run_partition(path: str, workers: int, k: int) -> dict:
    """Replay the whole file, applying only messages whose stock locate
    satisfies locate % workers == k. Every message carries its locate, so each
    symbol's state lives entirely in one worker."""
    book = RefBook()
    msgs = 0
    with open(path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as buf:
        size = len(buf)
        off = 0
        while off + 2 <= size:
            length = (buf[off] << 8) | buf[off + 1]
            p = off + 2
            if length == 0 or p + length > size:
                raise ValueError(f"bad frame at {off}")
            off = p + length
            msgs += 1
            t = buf[p]
            if t not in (0x41, 0x46, 0x45, 0x43, 0x58, 0x44, 0x55):  # A F E C X D U
                continue
            loc = (buf[p + 1] << 8) | buf[p + 2]
            if loc % workers != k:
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
            else:
                old, new, shares, price = _REPL.unpack_from(buf, p + 11)
                book.replace(loc, old, new, shares, price)
            book.fold(loc)
    return {"msgs": msgs, "chain": book.chain, "anomalies": book.anomalies,
            "live_end": len(book.orders), "peak_live_partition": book.peak_live}


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("path")
    ap.add_argument("--json", required=True)
    ap.add_argument("--workers", type=int, default=os.cpu_count() or 1)
    a = ap.parse_args(argv)
    t0 = time.time()
    with ProcessPoolExecutor(max_workers=a.workers) as ex:
        parts = list(ex.map(run_partition, [a.path] * a.workers, [a.workers] * a.workers,
                            range(a.workers)))
    chain: dict[int, list[int]] = {}
    anomalies = {k: 0 for k in parts[0]["anomalies"]}
    live_end = 0
    for p in parts:
        assert p["msgs"] == parts[0]["msgs"]
        chain.update(p["chain"])
        for k, v in p["anomalies"].items():
            anomalies[k] += v
        live_end += p["live_end"]
    out = {
        "messages": str(parts[0]["msgs"]),
        "updates": str(sum(c[0] for c in chain.values())),
        "live_end": str(live_end),
        "anomalies": {k: str(v) for k, v in sorted(anomalies.items())},
        "by_locate": {str(l): [str(c[0]), f"{c[1]:016x}", str(c[2])] for l, c in sorted(chain.items())},
    }
    with open(a.json, "w") as f:
        json.dump(out, f, indent=1)
    print(f"python ref book: {out['messages']} messages, {out['updates']} updates, "
          f"{len(chain)} symbols, {time.time() - t0:.1f}s -> {a.json}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
