# Benchmark hardware

## HW-1 (primary)

| Item | Value |
|---|---|
| Machine | Apple Mac15,13 (MacBook Air 15", M3), **fanless** |
| CPU | Apple M3: 4 performance + 4 efficiency cores |
| Cache (P-cluster) | L1d 128 KiB per core, L2 16 MiB shared |
| RAM | 24 GB unified memory, 16 KiB pages |
| OS | macOS 15.7.3 (build 24G419), Darwin 24.6.0 |
| Compiler | Apple clang 17.0.0 (clang-1700.3.19.1), `-O3 -DNDEBUG -mcpu=native -std=c++20` (CMake `release` preset; confirmed from compile_commands.json) |
| Storage | internal SSD. The in-memory modes (`framing`, `decode`) don't time I/O. The end-to-end modes (`gz`, `mmap_decode`) include it. |

### Known sources of noise
- **macOS doesn't let you pin a thread to a core.** The scheduler normally puts a busy foreground thread on a performance core, but this isn't guaranteed.
- **The machine is fanless.** Long runs can be thermally throttled. Each benchmark reports the min, median and max over repeated runs (10 for the parser, 5 for the order book, whose runs take minutes each), so throttling shows up as spread.
- **Power state:** each results-log row records it. The early runs (R-007 to R-011 and R-015) were **on battery** and are superseded. Every number now in the README (R-017 to R-026) was measured **on AC power** with Low Power Mode off.
- Background apps are closed during benchmark runs, but other system activity can't be fully controlled.
