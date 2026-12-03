# itch-lob: Nasdaq ITCH 5.0 parser and order book

A C++20 parser for Nasdaq TotalView-ITCH 5.0 (the binary message-by-message market data feed) and an order-level limit order book rebuilt from it for every symbol. Both are verified on a full trading day of real Nasdaq data and benchmarked on stated hardware.

Done so far: the parser and the order book, each checked against an independently written Python implementation on a full trading day, with four book designs compared head to head and fuzzing under sanitizers; a price-time matching engine; an event-driven execution simulator that replays the real day with exact queue positions; and an order management system with pre-trade risk checks and a binary audit log. Execution algorithms (TWAP, POV, passive-then-aggressive, VWAP) run on saved sets of parent orders, and a transaction cost analysis rebuilds their costs from the audit log with bootstrap confidence intervals. A pre-registered study of order-flow imbalance (M5) tests whether it predicts short-horizon price moves and trades it through the simulator net of costs: it doesn't predict them, and the strategy loses money. Still to come: the final writeup (M6). See [PLAN.md](PLAN.md).

## Results (dev day: Nasdaq ITCH file `S112825-v50`, Fri 2025-11-28, half trading day)

<!-- RESULTS:BEGIN -->
Every number below cites a row in [RESULTS_LOG.md](RESULTS_LOG.md). The benchmark numbers were produced by `scripts/reproduce_all.sh` from a clean build of commit `5aeb1b5`, and the audit-2 checks (R-027 to R-029) from commit `d846753`. The parser and order book rows were run on AC power; the M4 rows (matching engine, simulator, OMS) were run on battery, which is noted where it matters for timing. Hardware: Apple M3 MacBook Air (fanless), 24 GB RAM, Apple clang 17 `-O3 -mcpu=native` ([docs/HARDWARE.md](docs/HARDWARE.md)).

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

## Build and run

```bash
cmake --preset release && cmake --build --preset release -j
cmake --preset asan && cmake --build --preset asan -j && ctest --preset asan
(cd python && uv run --with pytest pytest -q)

scripts/download_itch.sh S112825-v50.txt.gz        # ~4.7 GB, from emi.nasdaq.com
scripts/verify_day.sh data/raw/S112825-v50.txt.gz  # C++ vs Python full-day cross-check
scripts/run_bench.sh  data/raw/S112825-v50.txt.gz  # parser benchmarks, raw output in results/raw/
scripts/reproduce_all.sh data/raw/S112825-v50.txt.gz # every result in this README, from a clean build (55 min on HW-1)
```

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

- The Python reference comparison covers the top 5 price levels per side (price, shares, order count). Deeper levels and the order of orders within a level are checked C++ against C++ (invariants, property tests, fuzzing).
- All numbers come from a single fanless laptop (MacBook Air M3), with no core pinning, which macOS doesn't support. Numbers on other machines will differ.
- Latency percentiles come from a single full-day run per implementation, include ITCH decode and timer overhead, and are quantized to 41.67 ns.
- Both decoders come from the same reading of the spec, so a misreading the two share would not be caught (see docs/VERIFICATION.md).
- M5 research: Nasdaq displayed quotes only (not the NBBO), no hidden liquidity, and no market impact from simulated orders. The sample is 5 train, 1 validation and 2 test days from one month, and 9 tickers chosen on one half day. Fees are today's base rates applied to December 2025, with no SEC/FINRA fees or borrow costs.
- The dev day is a half trading day (the day after Thanksgiving). Its compressed file (4.7 GB) is smaller than those of the full December 2025 days (7.9–12.8 GB), so a full session very likely has more messages. That hasn't been measured yet.
