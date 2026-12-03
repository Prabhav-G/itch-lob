# itch-lob: Nasdaq ITCH 5.0 parser, order book, execution simulator and order-flow research

A C++20 system built on real Nasdaq TotalView-ITCH 5.0 data (the binary message-by-message feed). It covers:
- **Parser and order book:** decode the feed and rebuild every symbol's order book.
- **Execution:** replay the day through a price-time matching engine and an event-driven simulator, which places strategy orders in the real queues. Orders pass through an order management system with pre-trade risk checks and an audit log.
- **Execution algorithms:** TWAP, POV, passive-then-aggressive and VWAP, with a transaction cost analysis of each.
- **Research:** a pre-registered test of whether order-flow imbalance predicts short-horizon price moves, including trading it net of costs.

Each part is checked against an independently written reference, and every number is logged with the command that produced it ([RESULTS_LOG.md](RESULTS_LOG.md)). Negative results are reported as measured.

## Key results

| | Result | Log |
|---|---|---|
| Parser | 353.4M messages of a real day decoded, **exact match** with an independent Python decoder; **119.8–121.9 M msg/s** full decode in memory (two runs) | R-017, R-021, R-072 |
| Order book | **exact match** with an independent Python reference book (top 5 levels, after every one of 343.4M book updates, 12,056 symbols); **137.8–160.4 ns/msg**, 2.5–2.6× faster than an STL baseline (two runs) | R-024, R-030, R-072 |
| Matching engine | identical to a naive reference matcher on 160K operations and 100K fuzzed streams; 40.2–40.9 ns/op | R-034, R-035, R-037, R-072 |
| Execution simulator | strategy orders get real queue positions; the replayed book is unchanged by them; reruns byte-identical | R-040, R-045 |
| Execution algorithms + TCA | 4 algorithms × 3 fill models × 2 latencies on a full day; every fill rebuilt from the audit log by a separate checker. No paired comparison of total cost between algorithms excludes 0 at 95%, on either day | R-054, R-070 |
| OFI research | OFI explains **R² 0.49** of the same 10 s price change, but **−0.0001 [−0.0003, 0.0001]** of the next 10 s out of sample (pre-registered primary test: not predictive); the threshold strategy loses money after costs | R-061, R-066, R-067 |

![OFI: same interval vs next interval](docs/figures/ofi_same_vs_next.png)

## Architecture

```mermaid
flowchart LR
  F[ITCH 5.0 file<br/>.gz or raw] --> P[parser<br/>zero-copy, strict]
  P --> B[order book<br/>4 designs, one ITCH core]
  P --> X[itch_filter<br/>9 research tickers]
  B --> S[execution simulator<br/>real queues, fill models, latency]
  S <--> O[OMS<br/>state machine, risk checks, audit log]
  O <--> A[execution algos<br/>TWAP, POV, PA, VWAP]
  O <--> R[OFI strategy]
  X --> G[ofi_grid<br/>per-second quotes + OFI]
  G --> Y[Python research<br/>regressions, bootstrap, signals]
  Y --> R
  O --> L[(audit log)]
  L --> T[Python TCA and checks]
  P -. cross-checked .- PD[Python decoder]
  B -. cross-checked .- PB[Python reference book]
  G -. cross-checked .- PG[Python OFI reference]
```

| Layer | Code |
|---|---|
| Parser, input | [lob/itch/parser.hpp](cpp/include/lob/itch/parser.hpp), [lob/io/input.hpp](cpp/include/lob/io/input.hpp) |
| Order book | [lob/book/order_book.hpp](cpp/include/lob/book/order_book.hpp), [lob/book/fast_book.hpp](cpp/include/lob/book/fast_book.hpp) |
| Matching engine | [lob/match/engine.hpp](cpp/include/lob/match/engine.hpp) |
| Simulator | [lob/sim/sim.hpp](cpp/include/lob/sim/sim.hpp) |
| OMS and risk | [lob/oms/oms.hpp](cpp/include/lob/oms/oms.hpp), [lob/oms/audit_log.hpp](cpp/include/lob/oms/audit_log.hpp) |
| Execution algorithms | [lob/algo/exec_algos.hpp](cpp/include/lob/algo/exec_algos.hpp) |
| OFI grid and strategy | [lob/research/ofi.hpp](cpp/include/lob/research/ofi.hpp), [lob/research/ofi_strategy.hpp](cpp/include/lob/research/ofi_strategy.hpp) |
| Python references, TCA, research | [python/lobref/](python/lobref/) |

Design notes for each layer are in [docs/DESIGN.md](docs/DESIGN.md); how the parser and book are verified is in [docs/VERIFICATION.md](docs/VERIFICATION.md).

## Detailed results

<!-- RESULTS:BEGIN -->
Every number below cites a row in [RESULTS_LOG.md](RESULTS_LOG.md). Unless a section says otherwise, it uses the dev day: Nasdaq ITCH file `S112825-v50`, Fri 2025-11-28, a half trading day. The benchmark numbers were produced by `scripts/reproduce_all.sh` from a clean build of commit `5aeb1b5`, and the audit-2 checks (R-027 to R-029) from commit `d846753`. The parser and order book rows were run on AC power; the M4 rows (matching engine, simulator, OMS) were run on battery, which is noted where it matters for timing. The final reproduction (R-072: clean build of `35eda4d`, AC power) gave identical correctness results for everything. Parser and matching-engine timings were within 3%, but the book benchmarks were 12–16% slower than below, for reasons not established (noted at the ablation table). Hardware: Apple M3 MacBook Air (fanless), 24 GB RAM, Apple clang 17 `-O3 -mcpu=native` ([docs/HARDWARE.md](docs/HARDWARE.md)).

### Parser

| Check | Result | Log |
|---|---|---|
| Messages decoded | **353,357,889** (11.27 GB uncompressed, 17 message types, 12,077 stocks) | R-001, R-017 |
| C++ vs independent Python decoder (per-type + per-stock field checksum) | **exact match** (reproduced byte for byte on rerun) | R-002, R-017 |
| C++ mmap vs C++ `.gz` streaming | **exact match** | R-003, R-017 |
| Framing/spec errors | 0 unknown types, 0 bad lengths, 0 trailing bytes; file ends with End of Messages | R-004, R-027 |
| Sanity checks | 0 timestamp reversals, 0 out-of-range timestamps, sides or prices | R-005 |

Throughput, full day. 10 runs each; the table shows the median, with the range in brackets.

| Mode | M msg/s | GB/s | What it measures | Log |
|---|---|---|---|---|
| `framing` | **430.5** [411.4–435.1] | 13.73 | length walk + type count, data in RAM | R-020 |
| `decode` | **121.9** [110.4–122.5] | 3.89 | every field decoded into typed structs + digest, data in RAM (8.2 ns/msg amortized) | R-021 |
| `gz` | 23.5 [23.1–23.5] | 0.75 | end-to-end from the 4.7 GB `.gz`, limited by single-threaded zlib inflate | R-023 |
| `mmap_decode` | 19.7 [18.8–20.3] | 0.63 | end-to-end from an mmap of the 11.3 GB raw file, limited by paging | R-022 |

In memory, full decoding is 5.2× faster than the fastest way of getting the bytes off disk (`.gz`). For whole-day replay on this machine, the bottleneck is decompression and I/O, not the parser.

### Order book (full day, all symbols)

| Check | Result | Log |
|---|---|---|
| Book anomalies (unknown/duplicate order ref, over-execute/cancel, bad side, locate mismatch) | **0** across 343,399,559 book-changing messages | R-018 |
| Orders left at end of day | 0 (peak 5,104,025 live) | R-018 |
| Four implementations agree on top of book after every **book-changing** message (343,399,559 of 353,357,889) | identical hash | R-019 |
| **Independent Python reference book** agrees with the C++ books on the top 5 levels per side, after every book-changing message, for all 12,056 symbols | **exact match** | R-030 |
| Fuzzing (ASan + UBSan): parser, and all four books on arbitrary order streams | 0 failures: 100K + 30K random inputs locally; coverage-guided libFuzzer in CI (176K book runs per CI run, streams of up to 1,000 operations) | R-031, R-033 |
| Full invariant check mid-day (3.6M–5.0M live orders), including price-level ordering | 10 of 10 PASS | R-019, R-029 |
| Crossed books | all 102,856 crossed updates came while a symbol was halted, paused or quote-only, or within 10 ms of resuming from a volatility pause | R-018, R-028 |

**Data-structure ablation** (parse + book update, data in RAM; throughput is the median of 5 runs; latency comes from one full-day run, with each of 353M messages timed individually):

| Implementation | ns/msg | Speedup | p50 | p99 | p99.9 | Log |
|---|---|---|---|---|---|---|
| `std`: `unordered_map` + `std::map` + `std::list` | 362.9 | 1.00× | 292 ns | 1,375 ns | 1,833 ns | R-024, R-025 |
| `pool`: pooled intrusive orders | 296.6 | 1.22× | 208 ns | 1,292 ns | 1,750 ns | R-024, R-025 |
| `open`: + open-addressing order index | 177.9 | 2.04× | 125 ns | 875 ns | **1,208 ns** | R-024, R-025 |
| `vec`: + sorted-vector price levels | **137.8** | **2.63×** | **83 ns** | 875 ns | 1,833 ns | R-024, R-025 |

**Final reproduction** (R-072, same harness, AC power, laptop charging after an hour of load): std 407.6, pool 327.4, open 197.2, vec **160.4 ns/msg (2.54×)**. That is 12–16% slower than the table, with the same ranking. Latency p50/p99 is unchanged for `vec` (83/875 ns); its p99.9 is 2,000 ns. Run-to-run differences of this size across sessions are a limit of benchmarking on a fanless laptop without core pinning.

### Matching engine (M4a, synthetic order flow)

| Check | Result | Log |
|---|---|---|
| Matches a naive O(n) reference matcher on 160K random operations (identical reports), plus fuzzing against it | **exact match**; 0 differences in 100K fuzzed streams; seeded bugs caught | R-034, R-037 |
| Throughput, 10M ops (70% new orders, 25% cancels, 5% replaces; 29.5% of new orders trade on arrival) | **40.9 ns/op (24.5M ops/s)**, median of 10 runs, on battery; rerun 37.7 ns/op | R-035, R-049 |
| Per-operation latency | p99 **167 ns**, p99.9 708 ns (p50 is at the 41.7 ns timer resolution) | R-036 |

### Execution simulator (M4b)

| Check | Result | Log |
|---|---|---|
| Replaying the day with and without shadow orders leaves the book unchanged | hash equals R-019 in all 8 full-day runs | R-040 |
| Queue model on real data: executions behind us while orders were still ahead | **0** (35 before a bug fix the counter exposed) | R-040, R-043 |
| Is the displayed queue FIFO? | plain executions (`E`): **99.79%** FIFO; executions at a price other than the displayed one (`C`): 12% | R-039 |
| Passive fill rate, 800 probe orders (pessimistic / main / optimistic model) | **81.3% / 87.9% / 89.0%** | R-041, R-049 |
| Latency sensitivity | no change at 100 µs; fill rate falls from 87.9% to 87.6% at 100 ms | R-042 |
| Property test: every fill traced to its cause and within budget (150 random runs, all models), plus repeated sweeps never taking the same shares twice | **0 violations**; full-day reruns identical | R-044, R-045, R-049 |

### Order management and pre-trade risk (M4c)

| Check | Result | Log |
|---|---|---|
| Order state machine vs a hand-written truth table | all 49 (state, event) pairs match | R-047 |
| Risk limits under random flow, limits and strategies (size, worst-case position incl. open orders, price band, open orders, throttle, kill switch) | **0 breaches** in 40 random runs (4,767 fills, 13,385 risk rejects); 3 seeded bugs caught | R-047 |
| Audit log reconstructs positions and fills; C++ and Python readers agree | exact match | R-047, R-048 |

### Execution algorithms (M4d, 100 saved parent orders, 152,500 shares, full day)

| Check | Result | Log |
|---|---|---|
| Property test (216 random runs: 3 algorithms × 3 fill models × 2 latencies): a parent is never over-committed, children stay in its window and on its side, the log attributes every fill | **0 violations**; 10 planted bugs each caught | R-050, R-052 |
| TWAP / POV / passive-then-aggressive, 18 full-day runs (all fill models, 0 and 1 ms) | all 100 parents completed by the deadline in every run; 0 risk rejects; book hash unchanged; reruns byte-identical; an independent Python check of the audit logs agrees on every parent | R-051, R-052 |
| Passive share of filled shares, passive-then-aggressive (trade-through / queue / touch model) | **98.9% / 99.8% / 99.9%** | R-051 |
| Cost vs arrival mid, share-weighted, queue model, 0 latency (TWAP / POV / PA; positive = paid more than the benchmark) | **2.44 / 1.64 / 1.72 bps**; vs interval VWAP +0.39 / −0.40 / −0.31 bps. Confidence intervals in the TCA table below | R-051 |

### Transaction cost analysis (M4e, same 18 runs; 95% bootstrap CIs over the 100 parents)

| Measure | Result | Log |
|---|---|---|
| Implementation shortfall vs arrival mid, queue model, 0 latency (TWAP / POV / PA) | **2.44 [−0.29, 5.26] / 1.64 [0.10, 3.20] / 1.72 [0.49, 3.18] bps**; fill rate 100% and opportunity cost 0 in all 18 runs | R-054 |
| Paired differences on the same parents (POV−TWAP / PA−TWAP / PA−POV) | −0.80 [−3.65, 2.23] / −0.72 [−3.91, 2.61] / +0.08 [−0.87, 1.18] bps: **no algorithm is distinguishable on total cost from one day** | R-054 |
| Spread paid (vs mid at each fill): TWAP / POV / PA | 0.92 / 1.02 / 0.32 bps; **PA pays 0.60 [0.43, 0.77] bps less than TWAP**, same sign under all three fill models. The rest of the cost is timing: the mid moving between arrival and fill | R-054 |
| PA's passive fills, effective half-spread vs fill-time mid | **+0.32 [0.21, 0.42] bps: no spread earned.** 85% of passive shares filled only after the market reached or passed the resting price; re-pegging every 10 ms instead of every 1 s lowers spread paid by 0.25 [0.17, 0.33] bps | R-055 |

**Takeaways:**
- **No single winner.** `vec` has the best throughput and median, but `open` has the best p99.9. Inserting into a sorted vector shifts elements when a book is deep, which shows up in the tail of adds and replaces (R-025).
- The worst single messages (63–345 ms, all adds) are consistent with a one-time hash index resize while millions of orders are live. In isolation, that resize takes 34–49 ms (R-026). Pre-sizing the index is the obvious fix and hasn't been done yet.
- Latency resolution is one timer tick, 41.67 ns, so medians are quantized to that step.
- The log keeps two invalid measurements, each with an explanation, rather than deleting them: R-007 (the first parser harness measured disk paging) and R-016 (a broken timer).
### All four execution algorithms on a full day (M4d/M4e, 2025-12-12; 9 tickers, 100 new parents, 139,100 shares)

VWAP follows a per-ticker intraday volume curve estimated from the 4 earlier days only.

| Check / result | Value | Log |
|---|---|---|
| Volume curves vs an independent Python recount from the raw ITCH framing | **14,040 of 14,040 minute bins equal**; curve equals the recomputation exactly | R-069 |
| VWAP tests: unit tests + VWAP in the random property test | 0 violations in 288 runs; 9 of 9 planted bugs caught in the final code | R-069, R-070 |
| 24 runs: 4 algorithms × 3 fill models × 2 latencies | every parent filled; VWAP completes 100 of 100 by the deadline; book hash unchanged; reruns byte-identical | R-070 |
| Cost vs interval VWAP, queue model, 0 latency (VWAP / TWAP / POV / PA) | **+0.35 [−0.24, 0.89] / +0.54 [−0.10, 1.12] / +1.31 [−5.51, 7.55] / +1.31 [−5.37, 7.42] bps** | R-070 |
| Paired VWAP − TWAP on the same parents | −0.19 [−0.44, 0.08] bps: not distinguishable from one day; VWAP pays 0.18 [0.11, 0.24] bps less spread (53,092 small children vs 2,000) | R-070 |

The first VWAP version targeted the curve at the current time, which left every parent's last second to the post-deadline cleanup (0 of 100 complete by the deadline). It now targets the curve through the next check, the way TWAP sends each slice at its start. Both runs are logged (R-069, R-070).

![Execution algorithm costs](docs/figures/algo_costs.png)

### Order-flow imbalance research (M5; train 2025-12-08 to 12-12, validation 12-16, test 12-17 and 12-18; 9 tickers)

The plan, the metrics and both decision rules were committed before the validation and test days were downloaded ([EVAL_PLAN.md](research/prereg/EVAL_PLAN.md); the git history shows the order). The test days were used once.

| Check / result | Value | Log |
|---|---|---|
| Data: size vs server, filtered books equal the full-day books, C++ OFI grid vs an independent Python reference | 8 of 8 days pass; **210,600 of 210,600 ticker-seconds identical on every day** | R-058, R-060, R-062, R-065 |
| 5.2 contemporaneous Δmid on OFI (Cont, Kukanov and Stoikov), 10 s, train days | **β > 0 in 45 of 45 ticker-days; median R² 0.49** (SPY 0.71, IWM 0.74, AVGO 0.24) | R-061 |
| 5.3 **predictive** (pre-registered primary): lagged OFI → next 10 s Δmid, pooled out-of-sample R² on the test days | **−0.0001 [−0.0003, 0.0001]: no predictive power shown.** IC 0.002 [−0.004, 0.008], hit rate 0.502 | R-066 |
| 5.4 threshold strategy through the OMS and simulator, net of spread and Nasdaq fees (θ = 2 chosen on validation; aggressive exit, queue model, 1 ms) | **4 trades, −$54.58 net; −$13.65 per trade [−$41.45, +$2.99]: not profitable.** Identical under all 3 fill models and both latencies; passive exit −$60.23 | R-064, R-067 |
| Post-test audit: independent recomputation (numpy only), grids rebuilt byte for byte, deviations checked | every number reproduced; 2 deviations recorded, neither changes any trade | R-068 |

OFI describes the price change over the same interval well, but not the next one. With 2 test days and 4 trades, the strategy result is weak evidence either way.

<!-- RESULTS:END -->

## Design

- **Zero-copy, strict parsing** ([parser.hpp](cpp/include/lob/itch/parser.hpp)).
  - Parsing works in place over any byte buffer (a memory-mapped file or a read chunk), with no copying. Each `[u16 length][payload]` frame is checked against the spec length for its type.
  - An unknown type or a wrong length stops parsing with an error. Nothing is skipped silently.
  - Fields are decoded with `memcpy` + byte-swap. With Apple clang 17 `-O3` on arm64, each 16/32/64-bit field compiles to one load plus one byte-reverse instruction (`ldr` + `rev`). The 48-bit timestamp takes two loads.
- **Static dispatch.**
  - The message handler is a template parameter, so each decoded message is passed to an inlinable `on(const T&)` overload with no virtual calls.
  - Handlers derive from `NullHandler` and override only the message types they need.
- **Streaming `.gz` input** ([input.hpp](cpp/include/lob/io/input.hpp)). zlib decompresses into a chunk buffer, and a message split across chunk boundaries is carried over to the next chunk. Unit tests check every chunk size from 1 to 64 bytes.
- **All 23 ITCH 5.0 message types**, including the 2023 `O` (Direct Listing with Capital Raise) message.
- **Order book** ([order_book.hpp](cpp/include/lob/book/order_book.hpp), [fast_book.hpp](cpp/include/lob/book/fast_book.hpp)). The book is policy-based: the order index and price-level structures are template parameters, so all four designs share one implementation of the ITCH semantics. [docs/DESIGN.md](docs/DESIGN.md) covers the semantics, the crossed-book analysis and the reasoning behind each design.

## Verification

Summary below. Full details are in [docs/VERIFICATION.md](docs/VERIFICATION.md).

1. **Independent Python decoder** ([decoder.py](python/lobref/decoder.py)). Layouts are `(name, width)` tables compiled to `struct` formats, not the C++ byte offsets.
2. **Shared digest.** Both implementations compute a position-weighted checksum of every decoded field, for each message type and each stock. On real data, C++ via mmap, C++ via `.gz` streaming and Python must agree **exactly**.
3. **Unit tests** (GoogleTest, also run under ASan and UBSan): every field of hand-built messages, malformed input, and streaming reassembly.
4. **Synthetic cross-check.** Random field values for all 23 types, compared C++ vs Python. This also covers types that are rare in real data.
5. **Sanity checks.** Timestamps must never decrease and stay under 24h. In A, F and P messages, the side field must be B/S and prices must be at most the spec maximum.
6. **Independent Python reference book** ([ref_book.py](python/lobref/ref_book.py)). Per-symbol hash chains of the top 5 levels after every book-changing message must equal the C++ books' chains. All four C++ book designs must also agree with each other (R-019, R-030).
7. **Execution stack.**
   - The matching engine is checked against a naive reference matcher and fuzzed.
   - The simulator, OMS and algorithms are checked by property tests over random flows and strategies, plus a separately written Python reader that rebuilds every fill and position from the binary audit log (R-044, R-047, R-050, R-052).
8. **Research data.** Every research day's C++ OFI grid must equal an independent Python grid built on the reference book. The post-test audit recomputes every reported number without the project's analysis code (R-058, R-068).
9. **Planted bugs.** Each test suite is checked by introducing known bugs and confirming a test fails. The counts are logged with each component.

## Build and run

```bash
cmake --preset release && cmake --build --preset release -j
cmake --preset asan && cmake --build --preset asan -j && ctest --preset asan
(cd python && uv run --with pytest pytest -q)

scripts/download_itch.sh S112825-v50.txt.gz        # ~4.7 GB, from emi.nasdaq.com
scripts/verify_day.sh data/raw/S112825-v50.txt.gz  # C++ vs Python full-day cross-check
scripts/run_bench.sh  data/raw/S112825-v50.txt.gz  # parser benchmarks, raw output in results/raw/
scripts/reproduce_all.sh data/raw/S112825-v50.txt.gz # every dev-day result in this README, from a clean build (~1 h on HW-1)

# M5 research and the full-day algorithm run
scripts/m5_train_chain.sh                       # 5 train days: download, filter, verify the books, OFI grid + Python cross-check
scripts/filter_day.sh S121625-v50.txt.gz        # the same for one day (validation, then the 2 test days)
(cd python && uv run python -m lobref.ofi_research contemporaneous \
   ../data/derived/S12{08,09,10,11,12}25-ofi.csv --out ../results/raw/m5-contemporaneous)
scripts/m5_test_run.sh                          # the single test-day run (refuses to run twice)
python scripts/m5_audit_recompute.py            # independent recomputation (R-068)
ALGOS="twap pov pa vwap" CURVE=config/vwap_curve_S121225.csv \
  scripts/run_exec_algos.sh data/derived/S121225-m5.bin config/parents_S121225_s1.csv
(cd python && uv run --group figures python ../scripts/make_figures.py)   # README figures
```

Exact commands for every number are in the "command" column of [RESULTS_LOG.md](RESULTS_LOG.md).

**Freeing disk space.** All bulky market data lives in `data/raw/` and `data/derived/`, and both are gitignored. One script deletes it:

```bash
scripts/cleanup_data.sh                  # dry run: lists files and total size
scripts/cleanup_data.sh --bin-only --yes # delete only the uncompressed .bin files (keeps the .gz)
scripts/cleanup_data.sh --yes            # delete all data, but only if results are committed and pushed
scripts/cleanup_data.sh --yes --force    # delete all data without the safety checks
```

Everything can be re-downloaded and checked against [data/MANIFEST.md](data/MANIFEST.md).

## Benchmark method

The hardware is in [docs/HARDWARE.md](docs/HARDWARE.md).

- **`framing`:** walks the length prefixes and counts message types. This is an upper bound on parse speed.
- **`decode`:** decodes every field of every message into typed structs and computes the verification digest. This is the conservative number, because the digest is extra work on each message.
- **`gz`:** the same as `decode`, but decompressing the `.gz` file as it streams.
- **`mmap_decode`:** the same as `decode`, reading from a memory-mapped raw file. This includes page faults.

For `framing` and `decode`, the file is read into RAM in 1 GiB chunks, and that reading isn't timed. Only the parse calls are timed, and parser state carries across chunks, so the measurement still covers the whole file. `gz` and `mmap_decode` are timed end to end. Each mode reports the median, min and max of 10 runs, and the digest has to be identical on every run. Throughput in GB/s always counts **uncompressed** ITCH bytes.

## Limitations

**Data**
- Nasdaq data only. The quotes are Nasdaq's displayed best bid and offer, not the consolidated NBBO, and hidden liquidity is invisible except when it executes.
- The dev day used for the parser, book and M4 benchmarks is a half trading day (the day after Thanksgiving). Full days have 1.7–2.7× as many messages (590M–941M, R-071), and the per-message rates haven't been measured on a full day.

**Verification**
- The Python reference book is compared on the top 5 price levels per side (price, shares, order count). Deeper levels and the order of orders within a level are checked C++ against C++ (invariants, property tests, fuzzing).
- Both decoders come from the same reading of the spec, so a misreading the two share would not be caught (see docs/VERIFICATION.md).

**Benchmarks**
- All numbers come from one fanless laptop (MacBook Air M3) with no core pinning, which macOS doesn't support. Numbers on other machines will differ.
- Latency percentiles come from a single full-day run per implementation, include ITCH decode and timer overhead, and are quantized to 41.67 ns.

**Simulation and execution**
- Simulated orders have no market impact: the replayed market never reacts to them. Aggressive fills are optimistic for large orders, and passive fills depend on the fill model, so every result is reported under three models.
- Each execution comparison is one day and 100 parent orders. VWAP's curve comes from only 4 earlier days.

**Research (M5)**
- Small sample: 5 train, 1 validation and 2 test days from one month, and 9 tickers chosen on one half day.
- The strategy made 4 test trades, so its confidence interval is wide.
- Fees are today's Nasdaq base rates applied to December 2025, with no SEC or FINRA fees and no borrow cost for shorts.
