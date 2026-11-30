import json
import os
import subprocess
from pathlib import Path

import pytest

from lobref import audit_log

ROOT = Path(__file__).resolve().parents[2]
DEMO = ROOT / "build" / os.environ.get("LOB_BUILD", "release") / "oms_demo"


@pytest.mark.skipif(not DEMO.exists(), reason="C++ oms_demo not built")
def test_python_reader_reconstructs_what_the_cpp_oms_recorded(tmp_path):
    log = tmp_path / "audit.bin"
    res = subprocess.run([str(DEMO), str(log)], capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    cpp = json.loads(res.stdout)
    recs = audit_log.read(str(log))
    assert len(recs) == cpp["records"]
    assert [r.seq for r in recs] == list(range(len(recs)))
    rc = audit_log.reconstruct(recs)
    assert sum(rc["position"].values()) == cpp["position"]
    for oid, o in cpp["orders"].items():
        assert rc["filled"].get(int(oid), 0) == o["filled"]
        assert rc["final_state"][int(oid)] == o["state"]
    assert rc["risk_rejects"] == cpp["risk_rejects"] == 1
    # times never go backwards
    assert all(a.time <= b.time for a, b in zip(recs, recs[1:]))


def test_rejects_truncated_file(tmp_path):
    p = tmp_path / "bad.bin"
    p.write_bytes(b"\x00" * 57)
    with pytest.raises(ValueError):
        audit_log.read(str(p))
