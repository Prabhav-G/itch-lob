"""Generate a synthetic ITCH 5.0 stream of realistic ORDER-BOOK activity for
differential testing: adds (A and F), partial and full executions (E and C),
cancels (X), deletes (D) and replaces (U) on live orders, across several
symbols, with prices both clustered near the touch and spread wide. Optionally
injects anomalies: unknown references, duplicate adds, over-executions and a
bad side.

Unlike synth.py (random field values for parser coverage), the references
here are consistent, so the book is exercised the way a real day exercises it.
"""
from __future__ import annotations

import random


def _msg(t: str, loc: int, ts: int, body: bytes) -> bytes:
    payload = t.encode() + loc.to_bytes(2, "big") + (0).to_bytes(2, "big") + ts.to_bytes(6, "big") + body
    return len(payload).to_bytes(2, "big") + payload


def make(n: int, seed: int, anomalies: bool = False, symbols: int = 6) -> bytes:
    rng = random.Random(seed)
    live: dict[int, list[int]] = {}  # ref -> [loc, shares]
    out = bytearray()
    next_ref = 1
    ts = 1_000_000_000
    for _ in range(n):
        ts += rng.randrange(1, 5000)
        loc = 1 + rng.randrange(symbols)
        px = (10_000 + rng.randrange(40)) if rng.random() < 0.8 else (5_000 + rng.randrange(10_000))
        r = rng.random()
        if anomalies and r < 0.03:
            kind = rng.randrange(4)
            if kind == 0:  # unknown reference
                out += _msg("E", loc, ts, (10**12 + rng.randrange(1000)).to_bytes(8, "big")
                            + (5).to_bytes(4, "big") + (1).to_bytes(8, "big"))
            elif kind == 1 and live:  # duplicate add of a live reference
                ref = next(iter(live))
                out += _msg("A", live[ref][0], ts, ref.to_bytes(8, "big") + b"B" + (1).to_bytes(4, "big")
                            + b"SYNTH   " + px.to_bytes(4, "big"))
            elif kind == 2 and live:  # over-execution
                ref = next(iter(live))
                l, sh = live.pop(ref)
                out += _msg("E", l, ts, ref.to_bytes(8, "big") + (sh + 7).to_bytes(4, "big") + (2).to_bytes(8, "big"))
            else:  # bad side
                out += _msg("A", loc, ts, next_ref.to_bytes(8, "big") + b"Z" + (10).to_bytes(4, "big")
                            + b"SYNTH   " + px.to_bytes(4, "big"))
                next_ref += 1
            continue
        if r < 0.40 or not live:
            sh = 1 + rng.randrange(1000)
            side = b"B" if rng.random() < 0.5 else b"S"
            if rng.random() < 0.1:
                out += _msg("F", loc, ts, next_ref.to_bytes(8, "big") + side + sh.to_bytes(4, "big")
                            + b"SYNTH   " + px.to_bytes(4, "big") + b"MPID")
            else:
                out += _msg("A", loc, ts, next_ref.to_bytes(8, "big") + side + sh.to_bytes(4, "big")
                            + b"SYNTH   " + px.to_bytes(4, "big"))
            live[next_ref] = [loc, sh]
            next_ref += 1
            continue
        ref = rng.choice(list(live)) if len(live) < 2000 else next(iter(live))
        l, sh = live[ref]
        if r < 0.55:  # execute (E or C), partial or full
            q = 1 + rng.randrange(sh)
            if rng.random() < 0.2:
                out += _msg("C", l, ts, ref.to_bytes(8, "big") + q.to_bytes(4, "big") + (3).to_bytes(8, "big")
                            + b"Y" + px.to_bytes(4, "big"))
            else:
                out += _msg("E", l, ts, ref.to_bytes(8, "big") + q.to_bytes(4, "big") + (3).to_bytes(8, "big"))
            live[ref][1] -= q
            if live[ref][1] == 0:
                del live[ref]
        elif r < 0.65:  # partial or full cancel
            q = 1 + rng.randrange(sh)
            out += _msg("X", l, ts, ref.to_bytes(8, "big") + q.to_bytes(4, "big"))
            live[ref][1] -= q
            if live[ref][1] == 0:
                del live[ref]
        elif r < 0.85:  # delete
            out += _msg("D", l, ts, ref.to_bytes(8, "big"))
            del live[ref]
        else:  # replace
            nsh = 1 + rng.randrange(1000)
            out += _msg("U", l, ts, ref.to_bytes(8, "big") + next_ref.to_bytes(8, "big")
                        + nsh.to_bytes(4, "big") + px.to_bytes(4, "big"))
            del live[ref]
            live[next_ref] = [l, nsh]
            next_ref += 1
    return bytes(out)
