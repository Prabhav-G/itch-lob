"""Compare two verification digests (C++ itch_stats vs Python decoder).

Exit status 0 only if they are identical in every field.

    python -m lobref.compare cpp.json py.json
"""
from __future__ import annotations

import json
import sys


def diff(a: dict, b: dict) -> list[str]:
    out = []
    for key in sorted(set(a) | set(b)):
        if key in ("by_type", "by_locate"):
            ka, kb = a.get(key, {}), b.get(key, {})
            for k in sorted(set(ka) | set(kb)):
                if ka.get(k) != kb.get(k):
                    out.append(f"{key}[{k}]: {ka.get(k)} != {kb.get(k)}")
        elif a.get(key) != b.get(key):
            out.append(f"{key}: {a.get(key)} != {b.get(key)}")
    return out


def main(argv=None) -> int:
    argv = argv if argv is not None else sys.argv[1:]
    with open(argv[0]) as f:
        a = json.load(f)
    with open(argv[1]) as f:
        b = json.load(f)
    d = diff(a, b)
    n_types, n_locs = len(a.get("by_type", {})), len(a.get("by_locate", {}))
    if d:
        print(f"MISMATCH: {len(d)} differences")
        for line in d[:50]:
            print("  " + line)
        return 1
    print(f"MATCH: messages={a['messages']} bytes={a['bytes']} types={n_types} "
          f"locates={n_locs} ts_decreases={a['ts_decreases']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
