"""Generate a synthetic ITCH 5.0 file with random field values for every
message type (including rare types such as 'O', 'V', 'K' that may not appear
in a given trading day). Used to cross-check the C++ and Python decoders on
inputs where every byte of every field is exercised.

    python -m lobref.synth out.itch --messages 200000 --seed 1
"""
from __future__ import annotations

import argparse
import random

from .decoder import BODY, HEADER


def make(n: int, seed: int) -> bytes:
    rng = random.Random(seed)
    types = sorted(BODY)
    out = bytearray()
    ts = 0
    for _ in range(n):
        t = rng.choice(types)
        fields = HEADER + BODY[t]
        body = bytearray()
        for i, (_, w) in enumerate(fields):
            if i == 0:
                body += t.encode()
            elif i == 3:  # timestamp: mostly increasing, like real data
                ts = min(ts + rng.randrange(0, 1_000_000), (1 << 48) - 1)
                body += ts.to_bytes(6, "big")
            else:
                body += rng.getrandbits(8 * w).to_bytes(w, "big")
        out += len(body).to_bytes(2, "big") + body
    return bytes(out)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--messages", type=int, default=200_000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args(argv)
    with open(a.out, "wb") as f:
        f.write(make(a.messages, a.seed))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
