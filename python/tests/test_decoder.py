import json
import os
import subprocess
from pathlib import Path

import pytest

from lobref import compare, decoder, synth

ROOT = Path(__file__).resolve().parents[2]


def _msg(t: str, values: list[int]) -> bytes:
    fields = decoder.HEADER + decoder.BODY[t]
    body = t.encode() + b"".join(v.to_bytes(w, "big") for (_, w), v in zip(fields[1:], values))
    return len(body).to_bytes(2, "big") + body


def test_lengths_match_spec():
    spec = {"S": 12, "R": 39, "H": 25, "Y": 20, "L": 26, "V": 35, "W": 12, "K": 28, "J": 35,
            "h": 21, "A": 36, "F": 40, "E": 31, "C": 36, "X": 23, "D": 19, "U": 35, "P": 44,
            "Q": 40, "B": 19, "I": 50, "N": 20, "O": 48}
    assert {t: sum(w for _, w in decoder.HEADER + b) for t, b in decoder.BODY.items()} == spec


def test_known_digest_value(tmp_path):
    # Same case as the C++ test Digest.KnownValue.
    p = tmp_path / "d.itch"
    p.write_bytes(_msg("D", [7, 9, 1000, 42]))
    r = decoder.decode_range(str(p), 0, p.stat().st_size)
    assert r["by_type"][ord("D")] == [1, 1 * ord("D") + 2 * 7 + 3 * 9 + 4 * 1000 + 5 * 42]


def test_bad_length_raises(tmp_path):
    p = tmp_path / "bad.itch"
    body = b"D" + bytes(19)  # D must be 19 bytes, this is 20
    p.write_bytes(len(body).to_bytes(2, "big") + body)
    with pytest.raises(ValueError):
        decoder.decode_range(str(p), 0, p.stat().st_size)


def test_parallel_equals_serial(tmp_path):
    p = tmp_path / "s.itch"
    p.write_bytes(synth.make(20_000, seed=3))
    j1, j4 = tmp_path / "1.json", tmp_path / "4.json"
    decoder.main([str(p), "--json", str(j1), "--workers", "1"])
    decoder.main([str(p), "--json", str(j4), "--workers", "4"])
    assert compare.diff(json.loads(j1.read_text()), json.loads(j4.read_text())) == []


CPP = ROOT / "build" / os.environ.get("LOB_BUILD", "release") / "itch_stats"


@pytest.mark.skipif(not CPP.exists(), reason="C++ itch_stats not built")
@pytest.mark.parametrize("seed", [1, 2, 3])
def test_cpp_matches_python_on_synthetic(tmp_path, seed):
    p = tmp_path / "s.itch"
    p.write_bytes(synth.make(100_000, seed=seed))
    jc, jp = tmp_path / "c.json", tmp_path / "p.json"
    res = subprocess.run([str(CPP), str(p), "--json", str(jc)], capture_output=True, text=True)
    if res.returncode != 0:  # surface sanitizer / error output in CI logs
        pytest.fail(f"itch_stats exited {res.returncode}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}")
    decoder.main([str(p), "--json", str(jp), "--workers", "2"])
    a, b = json.loads(jc.read_text()), json.loads(jp.read_text())
    assert len(a["by_type"]) == 23  # every message type exercised
    assert compare.diff(a, b) == []
