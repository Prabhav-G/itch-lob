"""Reader for the C++ OMS binary audit log (cpp/include/lob/oms/audit_log.hpp).

Each record is 56 bytes, little-endian, no file header:

    offset size field
         0    8 seq             record sequence number
         8    8 time            simulator time, ns since midnight
        16    8 order_id        exchange order id (0 for a risk reject)
        24    8 tag             strategy tag (e.g. parent order id)
        32    8 position_after  signed position in the symbol after the event
        40    4 price           order price, or fill price for FILL
        44    4 qty             order / fill / cancelled quantity
        48    2 locate
        50    1 event           see EVENTS
        51    1 side            0 buy, 1 sell
        52    1 state_after     see STATES
        53    1 reason          risk reason (RISK_REJECT) or fill kind (FILL)
        54    2 leaves          open quantity after the event (saturated at 65535)

Written independently of the C++ reader; a test checks that both reconstruct
the same positions and fills from a log the C++ OMS wrote.
"""
from __future__ import annotations

import struct
from collections import defaultdict
from dataclasses import dataclass

RECORD = struct.Struct("<QQQQqIIHBBBBH")
assert RECORD.size == 56

EVENTS = {1: "NEW_SENT", 2: "RISK_REJECT", 3: "ACK", 4: "FILL", 5: "CANCEL_SENT", 6: "CANCELLED",
          7: "REJECTED", 8: "CANCEL_REJECTED", 9: "ILLEGAL", 10: "KILL"}
STATES = ["PendingNew", "Acked", "PartiallyFilled", "PendingCancel", "Filled", "Cancelled", "Rejected"]
FILL_KINDS = {1: "aggressive", 2: "queue", 3: "trade_through", 4: "crossing_add"}
RISK_REASONS = {1: "bad_order", 2: "order_size", 3: "position", 4: "price_band", 5: "no_reference",
                6: "throttle", 7: "max_open", 8: "kill_switch"}


@dataclass(frozen=True)
class Record:
    seq: int
    time: int
    order_id: int
    tag: int
    position_after: int
    price: int
    qty: int
    locate: int
    event: str
    side: str
    state_after: str
    reason: int
    leaves: int


def read(path: str) -> list[Record]:
    data = open(path, "rb").read()
    if len(data) % RECORD.size:
        raise ValueError(f"{path}: size {len(data)} is not a multiple of {RECORD.size}")
    out = []
    for off in range(0, len(data), RECORD.size):
        (seq, time, oid, tag, pos, price, qty, loc, ev, side, st, reason, leaves) = RECORD.unpack_from(data, off)
        out.append(Record(seq, time, oid, tag, pos, price, qty, loc, EVENTS[ev], "buy" if side == 0 else "sell",
                          STATES[st], reason, leaves))
    return out


def reconstruct(recs: list[Record]) -> dict:
    """Positions and per-order fills from the log alone."""
    filled: dict[int, int] = defaultdict(int)
    cancelled: dict[int, int] = defaultdict(int)
    position: dict[int, int] = defaultdict(int)
    final_state: dict[int, str] = {}
    risk_rejects = 0
    for r in recs:
        if r.event == "FILL":
            filled[r.order_id] += r.qty
            position[r.locate] += r.qty if r.side == "buy" else -r.qty
        elif r.event == "CANCELLED":
            cancelled[r.order_id] += r.qty
        elif r.event == "RISK_REJECT":
            risk_rejects += 1
        if r.order_id:
            final_state[r.order_id] = r.state_after
    return {"filled": dict(filled), "cancelled": dict(cancelled), "position": dict(position),
            "final_state": final_state, "risk_rejects": risk_rejects}
