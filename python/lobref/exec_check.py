"""Independent check of an execution-algorithm run (M4d) from its two output
files: the binary audit log and the per-parent results CSV written by
cpp/apps/exec_run.cpp.

From the audit log alone it rebuilds, per parent (the child orders' tag):
  - filled shares and fill notional, split passive / aggressive by fill kind
  - that no child was sent while the parent's filled + open shares plus the
    new child would exceed the parent quantity (never over-committed)
  - that every child is on the parent's side and inside its window
    (start .. end + cleanup tail)
and compares them with the results CSV. It also recomputes the summary costs
(share-weighted, vs arrival mid and vs interval VWAP) with the same
definitions as exec_run, so the two implementations can be compared.

    python -m lobref.exec_check <audit.bin[.gz]> <results.csv> [--tail-ns N]
"""
from __future__ import annotations

import argparse
import csv
import gzip
import os
import sys
import tempfile
from collections import defaultdict

from lobref.audit_log import read


def load_audit(path: str):
    if path.endswith(".gz"):
        with gzip.open(path, "rb") as f, tempfile.NamedTemporaryFile(delete=False) as t:
            t.write(f.read())
            tmp = t.name
        try:
            return read(tmp)
        finally:
            os.unlink(tmp)
    return read(path)


def check(audit_path: str, results_path: str, tail_ns: int = 1_000_000_000) -> dict:
    recs = load_audit(audit_path)
    parents = {int(r["id"]): r for r in csv.DictReader(open(results_path))}
    errors: list[str] = []
    filled = defaultdict(int)
    notional = defaultdict(int)
    passive = defaultdict(int)
    aggressive = defaultdict(int)
    aggressive_notional = defaultdict(int)
    child_open: dict[int, int] = {}
    open_by_parent = defaultdict(int)
    children = defaultdict(int)
    for r in recs:
        if r.event in ("KILL", "RISK_REJECT"):
            if r.event == "RISK_REJECT":
                errors.append(f"risk reject for parent {r.tag} at {r.time}")
            continue
        p = parents.get(r.tag)
        if p is None:
            errors.append(f"record seq {r.seq} has unknown parent tag {r.tag}")
            continue
        if r.event == "NEW_SENT":
            side = "buy" if p["side"] == "B" else "sell"
            if r.side != side:
                errors.append(f"parent {r.tag}: child on the wrong side")
            if not (int(p["start_ns"]) <= r.time <= int(p["end_ns"]) + tail_ns):
                errors.append(f"parent {r.tag}: child at {r.time} outside its window")
            if filled[r.tag] + open_by_parent[r.tag] + r.qty > int(p["qty"]):
                errors.append(f"parent {r.tag}: over-committed at {r.time}")
            child_open[r.order_id] = r.qty
            open_by_parent[r.tag] += r.qty
            children[r.tag] += 1
        elif r.order_id in child_open:
            before = child_open[r.order_id]
            open_by_parent[r.tag] -= before - r.leaves
            child_open[r.order_id] = r.leaves
            if r.event == "FILL":
                filled[r.tag] += r.qty
                notional[r.tag] += r.qty * r.price
                (aggressive if r.reason == 1 else passive)[r.tag] += r.qty
                if r.reason == 1:
                    aggressive_notional[r.tag] += r.qty * r.price
    for pid, p in parents.items():
        for name, mine in (("filled", filled[pid]), ("fill_notional", notional[pid]),
                           ("passive_shares", passive[pid]), ("aggressive_shares", aggressive[pid]),
                           ("children", children[pid])):
            if int(p[name]) != mine:
                errors.append(f"parent {pid}: {name} csv={p[name]} log={mine}")
        if filled[pid] > int(p["qty"]):
            errors.append(f"parent {pid}: overfilled")
        if open_by_parent[pid] != 0:
            errors.append(f"parent {pid}: {open_by_parent[pid]} shares still open at the end")
    # summary costs, as exec_run defines them
    w_arr = w_vwap = sh = sh_vwap = 0.0
    for p in parents.values():
        q = int(p["filled"])
        if p["status"] == "skipped" or q == 0:
            continue
        sgn = 1.0 if p["side"] == "B" else -1.0
        avg = int(p["fill_notional"]) / q
        mid = (int(p["arrival_bid"]) + int(p["arrival_ask"])) / 2.0
        w_arr += sgn * (avg - mid) / mid * 1e4 * q
        sh += q
        dv = int(p["vol_end"]) - int(p["vol_start"])
        if dv > 0:
            vwap = (int(p["notional_end"]) - int(p["notional_start"])) / dv
            w_vwap += sgn * (avg - vwap) / vwap * 1e4 * q
            sh_vwap += q
    total_filled = sum(filled.values())
    return {
        "records": len(recs),
        "parents": len(parents),
        "children": sum(children.values()),
        "filled": total_filled,
        "passive_share": sum(passive.values()) / total_filled if total_filled else 0.0,
        "cost_vs_arrival_mid_bps": w_arr / sh if sh else 0.0,
        "cost_vs_interval_vwap_bps": w_vwap / sh_vwap if sh_vwap else 0.0,
        "errors": errors,
        # per parent, from the audit log alone (used by lobref.tca)
        "per_parent": {pid: {"filled": filled[pid], "fill_notional": notional[pid],
                             "passive_shares": passive[pid], "aggressive_shares": aggressive[pid],
                             "aggressive_notional": aggressive_notional[pid],
                             "passive_notional": notional[pid] - aggressive_notional[pid]}
                       for pid in parents},
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("audit")
    ap.add_argument("results")
    ap.add_argument("--tail-ns", type=int, default=1_000_000_000)
    a = ap.parse_args()
    out = check(a.audit, a.results, a.tail_ns)
    errs = out.pop("errors")
    out.pop("per_parent")
    print(" ".join(f"{k}={v:.6f}" if isinstance(v, float) else f"{k}={v}" for k, v in out.items()),
          f"errors={len(errs)}")
    for e in errs[:20]:
        print("  ", e)
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
