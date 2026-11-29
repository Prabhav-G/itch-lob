"""Independent reference decoder for Nasdaq TotalView-ITCH 5.0.

Written separately from the C++ parser: field layouts below are typed from the
spec tables as (name, width) lists, and decoding uses ``struct`` format strings
built from those widths rather than hand-written offsets. It produces the same
verification digest as ``cpp/include/lob/itch/digest.hpp`` (definition in
docs/VERIFICATION.md):

    every field, in spec order, is read as a big-endian unsigned integer
    (alpha fields included); field i gets weight i + 1;
    msg_digest = sum((i + 1) * value_i) mod 2**64

Usage:
    python -m lobref.decoder <raw ITCH file> --json out.json [--workers N]
"""
from __future__ import annotations

import argparse
import json
import mmap
import os
import struct
import sys
import time
from concurrent.futures import ProcessPoolExecutor

MASK = (1 << 64) - 1

# Common header: Message Type(1) Stock Locate(2) Tracking Number(2) Timestamp(6)
HEADER = [("message_type", 1), ("stock_locate", 2), ("tracking_number", 2), ("timestamp", 6)]

# Body fields per message type, from the ITCH 5.0 spec (rev. 2023-04-28).
BODY: dict[str, list[tuple[str, int]]] = {
    "S": [("event_code", 1)],
    "R": [("stock", 8), ("market_category", 1), ("financial_status", 1), ("round_lot_size", 4),
          ("round_lots_only", 1), ("issue_classification", 1), ("issue_subtype", 2),
          ("authenticity", 1), ("short_sale_threshold", 1), ("ipo_flag", 1),
          ("luld_ref_price_tier", 1), ("etp_flag", 1), ("etp_leverage_factor", 4),
          ("inverse_indicator", 1)],
    "H": [("stock", 8), ("trading_state", 1), ("reserved", 1), ("reason", 4)],
    "Y": [("stock", 8), ("reg_sho_action", 1)],
    "L": [("mpid", 4), ("stock", 8), ("primary_market_maker", 1), ("market_maker_mode", 1),
          ("market_participant_state", 1)],
    "V": [("level1", 8), ("level2", 8), ("level3", 8)],
    "W": [("breached_level", 1)],
    "K": [("stock", 8), ("ipo_quotation_release_time", 4), ("ipo_quotation_release_qualifier", 1),
          ("ipo_price", 4)],
    "J": [("stock", 8), ("auction_collar_reference_price", 4), ("upper_auction_collar_price", 4),
          ("lower_auction_collar_price", 4), ("auction_collar_extension", 4)],
    "h": [("stock", 8), ("market_code", 1), ("operational_halt_action", 1)],
    "A": [("order_reference_number", 8), ("buy_sell_indicator", 1), ("shares", 4), ("stock", 8),
          ("price", 4)],
    "F": [("order_reference_number", 8), ("buy_sell_indicator", 1), ("shares", 4), ("stock", 8),
          ("price", 4), ("attribution", 4)],
    "E": [("order_reference_number", 8), ("executed_shares", 4), ("match_number", 8)],
    "C": [("order_reference_number", 8), ("executed_shares", 4), ("match_number", 8),
          ("printable", 1), ("execution_price", 4)],
    "X": [("order_reference_number", 8), ("cancelled_shares", 4)],
    "D": [("order_reference_number", 8)],
    "U": [("original_order_reference_number", 8), ("new_order_reference_number", 8),
          ("shares", 4), ("price", 4)],
    "P": [("order_reference_number", 8), ("buy_sell_indicator", 1), ("shares", 4), ("stock", 8),
          ("price", 4), ("match_number", 8)],
    "Q": [("shares", 8), ("stock", 8), ("cross_price", 4), ("match_number", 8), ("cross_type", 1)],
    "B": [("match_number", 8)],
    "I": [("paired_shares", 8), ("imbalance_shares", 8), ("imbalance_direction", 1), ("stock", 8),
          ("far_price", 4), ("near_price", 4), ("current_reference_price", 4), ("cross_type", 1),
          ("price_variation_indicator", 1)],
    "N": [("stock", 8), ("interest_flag", 1)],
    "O": [("stock", 8), ("open_eligibility_status", 1), ("minimum_allowable_price", 4),
          ("maximum_allowable_price", 4), ("near_execution_price", 4), ("near_execution_time", 8),
          ("lower_price_range_collar", 4), ("upper_price_range_collar", 4)],
}

_FMT = {1: "B", 2: "H", 4: "I", 8: "Q"}


def _compile(fields: list[tuple[str, int]]):
    """Struct + weights. A 6-byte field is unpacked as H then I and recombined."""
    fmt, weights, six = ">", [], []
    for i, (_, w) in enumerate(fields):
        if w == 6:
            six.append(len(weights))
            fmt += "HI"
            weights += [(i + 1) << 32, i + 1]  # (hi << 32 | lo) * (i+1), split
        else:
            fmt += _FMT[w]
            weights.append(i + 1)
    return struct.Struct(fmt), tuple(weights)


LAYOUT = {}
for _t, _body in BODY.items():
    _fields = HEADER + _body
    _s, _w = _compile(_fields)
    LAYOUT[ord(_t)] = (_s, _w, sum(w for _, w in _fields))
# Header-only struct for stock locate and timestamp.
_HDR = struct.Struct(">BHHHI")


def frame_offsets(buf, n_chunks: int) -> list[int]:
    """Walk the length prefixes once; return message-aligned split offsets."""
    size = len(buf)
    target = [size * k // n_chunks for k in range(1, n_chunks)]
    cuts, off, ti = [0], 0, 0
    u16 = struct.Struct(">H").unpack_from
    while off + 2 <= size and ti < len(target):
        if off >= target[ti]:
            cuts.append(off)
            ti += 1
            continue
        off += 2 + u16(buf, off)[0]
    cuts.append(size)
    return cuts


def decode_range(path: str, start: int, end: int) -> dict:
    with open(path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as buf:
        by_type: dict[int, list[int]] = {}
        by_loc: dict[int, list[int]] = {}
        symbols: dict[int, str] = {}
        first_ts = last_ts = None
        ts_dec = 0
        max_ts = 0
        n = 0
        off = start
        layout = LAYOUT
        hdr = _HDR.unpack_from
        while off < end:
            if off + 2 > end:
                raise ValueError(f"truncated length prefix at {off}")
            length = (buf[off] << 8) | buf[off + 1]
            p = off + 2
            if p + length > end:
                raise ValueError(f"truncated message at {off}")
            t = buf[p]
            lay = layout.get(t)
            if lay is None:
                raise ValueError(f"unknown type {t!r} at {off}")
            st, weights, expect = lay
            if length != expect:
                raise ValueError(f"type {chr(t)} length {length} != {expect} at {off}")
            vals = st.unpack_from(buf, p)
            d = sum(w * v for w, v in zip(weights, vals)) & MASK
            _, loc, _, ts_hi, ts_lo = hdr(buf, p)
            ts = (ts_hi << 32) | ts_lo
            c = by_type.get(t)
            if c is None:
                by_type[t] = [1, d]
            else:
                c[0] += 1
                c[1] = (c[1] + d) & MASK
            c = by_loc.get(loc)
            if c is None:
                by_loc[loc] = [1, d]
            else:
                c[0] += 1
                c[1] = (c[1] + d) & MASK
            if t == 0x52:  # 'R'
                raw = bytes(buf[p + 11:p + 19]).rstrip(b" ")
                symbols[loc] = "".join(
                    "?" if (b < 0x20 or b > 0x7E or b in (0x22, 0x5C)) else chr(b) for b in raw)
            if first_ts is None:
                first_ts = ts
            elif ts < last_ts:
                ts_dec += 1
            last_ts = ts
            if ts > max_ts:
                max_ts = ts
            n += 1
            off = p + length
        return dict(by_type=by_type, by_loc=by_loc, symbols=symbols, first_ts=first_ts,
                    last_ts=last_ts, ts_dec=ts_dec, max_ts=max_ts, n=n, bytes=end - start)


def _merge(parts: list[dict]) -> dict:
    by_type: dict[int, list[int]] = {}
    by_loc: dict[int, list[int]] = {}
    symbols: dict[int, str] = {}
    ts_dec, max_ts, n, nbytes, prev_last = 0, 0, 0, 0, None
    for p in parts:
        for src, dst in ((p["by_type"], by_type), (p["by_loc"], by_loc)):
            for k, (c, s) in src.items():
                cur = dst.setdefault(k, [0, 0])
                cur[0] += c
                cur[1] = (cur[1] + s) & MASK
        symbols.update(p["symbols"])
        ts_dec += p["ts_dec"]
        if prev_last is not None and p["first_ts"] is not None and p["first_ts"] < prev_last:
            ts_dec += 1
        if p["last_ts"] is not None:
            prev_last = p["last_ts"]
        max_ts = max(max_ts, p["max_ts"])
        n += p["n"]
        nbytes += p["bytes"]
    return {
        "status": 0,
        "messages": str(n),
        "bytes": str(nbytes),
        "ts_decreases": str(ts_dec),
        "max_ts": str(max_ts),
        "by_type": {chr(t): [str(c), str(s)] for t, (c, s) in sorted(by_type.items())},
        "by_locate": {str(l): [symbols.get(l, ""), str(c), str(s)]
                      for l, (c, s) in sorted(by_loc.items())},
    }


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("path")
    ap.add_argument("--json", required=True)
    ap.add_argument("--workers", type=int, default=os.cpu_count() or 1)
    a = ap.parse_args(argv)
    t0 = time.time()
    with open(a.path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as buf:
        cuts = frame_offsets(buf, a.workers)
    t1 = time.time()
    print(f"framing pass: {t1 - t0:.1f}s, {len(cuts) - 1} chunks", file=sys.stderr)
    with ProcessPoolExecutor(max_workers=a.workers) as ex:
        parts = list(ex.map(decode_range, [a.path] * (len(cuts) - 1), cuts[:-1], cuts[1:]))
    out = _merge(parts)
    with open(a.json, "w") as f:
        json.dump(out, f, indent=2)
    print(f"decoded {out['messages']} messages in {time.time() - t0:.1f}s -> {a.json}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
