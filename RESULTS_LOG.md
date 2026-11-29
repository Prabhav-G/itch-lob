# Results log (append-only)

Rules:
- Every number that may appear in a README or on a resume gets a row here **when it is measured**.
- Never edit a row. If a result is superseded (bug found, harness changed), add a new row and mark the old one `SUPERSEDED by R-xxx`.
- Every row has a commit hash, the exact command, the hardware ID (see docs/HARDWARE.md) and the path to raw output.
- Record non-results and negative results too.

| ID | Date | Milestone | Metric | Value | Units | Runs (median [min, max]) | Commit | Hardware | Command | Raw output | Notes |
|---|---|---|---|---|---|---|---|---|---|---|---|
| R-001 | 2026-11-29 | sprint/M1 | Messages in dev day S112825-v50 (2025-11-28, half day) | 353,357,889 | messages | 1 run (deterministic) | uncommitted, source_sha256 1af75eb1… | HW-1 | `scripts/verify_day.sh data/raw/S112825-v50.txt.gz` | results/raw/S112825-v50/cpp_raw.txt | 11,269,366,583 uncompressed bytes; 17 message types present; 12,077 stock locates |
| R-002 | 2026-11-29 | sprint/M1 | C++ vs Python digest agreement, full dev day | exact match (0 differences) | — | 1 run | same as R-001 | HW-1 | same as R-001 | results/raw/S112825-v50/compare_cpp_py.txt | per-type and per-locate count + field-weighted checksum over all 353,357,889 messages |
| R-003 | 2026-11-29 | sprint/M1 | C++ mmap vs C++ .gz streaming digest agreement | exact match (0 differences) | — | 1 run | same as R-001 | HW-1 | same as R-001 | results/raw/S112825-v50/compare_raw_gz.txt | |
| R-004 | 2026-11-29 | sprint/M1 | Framing/spec errors on dev day | 0 unknown types, 0 bad lengths, 0 trailing bytes | — | 1 run | same as R-001 | HW-1 | same as R-001 | results/raw/S112825-v50/cpp_raw.txt | strict parser: any error stops the run |
| R-005 | 2026-11-29 | sprint/M1 | Sanity checks on dev day | 0 timestamp decreases; 0 ts ≥ 24h; 0 bad side; 0 price > 200000.0000 (A/F/P) | — | 1 run | same as R-001 | HW-1 | same as R-001 | results/raw/S112825-v50/cpp_raw.txt | max timestamp 61,500,000,025,812 ns (17:05:00) |
| R-006 | 2026-11-29 | sprint/M1 | Python reference decoder wall time, full dev day | 168.4 | s | 1 run | same as R-001 | HW-1 | same as R-001 | results/raw/S112825-v50/py.txt | 8 worker processes; context only, not a performance claim |
| R-007 | 2026-11-29 | sprint/M1 | **INVALID** first full-day benchmark (framing 22.9 M msg/s, decode 20.5 M msg/s median) | not a parse-speed measurement | M msg/s | 10 runs | source_sha256 1af75eb1… | HW-1 (battery) | `scripts/run_bench.sh … 10` | results/raw/bench-20261129-124421/ | Harness bug: the 11.3 GB mmap'd file did not stay resident in 24 GB RAM, so the runs measured paging/disk, not parsing (framing on a resident 1 GB prefix ran ~20× faster). Superseded by the chunked in-memory harness (R-008+). Kept as a record. |
| R-008 | 2026-11-29 | sprint/M1 | Parse throughput, **framing only** (length walk + type count), in-memory, full dev day | 428.5 (min 400.1, max 450.0); 13.67 GB/s median | M msg/s | 10 runs, median [min, max] | uncommitted, source_sha256 8d4dd900… | HW-1 (battery, Low Power Mode off) | `scripts/run_bench.sh data/raw/S112825-v50.txt.gz 10` | results/raw/bench-20261129-125233/framing.txt | file read into RAM in 1 GiB chunks (untimed); only parsing timed; 353,357,889 msgs every run |
| R-009 | 2026-11-29 | sprint/M1 | Parse throughput, **full decode of every field + verification digest**, in-memory, full dev day | 120.4 (min 113.2, max 121.9); 3.84 GB/s median | M msg/s | 10 runs | same as R-008 | HW-1 (battery) | same as R-008 | results/raw/bench-20261129-125233/decode.txt | median 2.935 s for 353,357,889 msgs ≈ 8.3 ns/msg (amortized, includes digest work); digest identical every run |
| R-010 | 2026-11-29 | sprint/M1 | End-to-end decode from **mmap of raw file** (includes paging; 11.3 GB file vs 24 GB RAM) | 20.1 (min 18.3, max 21.1); 0.640 GB/s median | M msg/s | 10 runs | same as R-008 | HW-1 (battery) | same as R-008 | results/raw/bench-20261129-125233/mmap_decode.txt | I/O / page-fault bound, not parser bound (compare R-009) |
| R-011 | 2026-11-29 | sprint/M1 | End-to-end decode **streaming from .gz** (single-thread zlib inflate) | 22.7 (min 21.5, max 23.2); 0.725 GB/s (uncompressed) median | M msg/s | 10 runs | same as R-008 | HW-1 (battery) | same as R-008 | results/raw/bench-20261129-125233/gz.txt | inflate bound; a whole half-day processes in ~15.6 s from the compressed file |

Hardware IDs:
- `HW-1`: Apple M3 (4P+4E), 24 GB, macOS Darwin 24.6, Apple clang 17.0.0. Full details in docs/HARDWARE.md.
