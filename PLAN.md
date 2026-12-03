# Plan: C++ limit order book + order-flow signal research

> **2026-11-29: the sprint is done** (repo: github.com/Prabhav-G/itch-lob). M0 and M1 are mostly complete. Still open from them: `itch_filter` and ticker selection, which are needed before research. M2 (order book, four implementations, ablation) completed 2026-11-29, ahead of schedule; two full audits followed (see RESULTS_LOG). Next: M3.
>
> **Original note: one-day sprint first.** To get a resume submittable right away, a reduced M0 + M1 is done in one day: the ITCH 5.0 parser, `itch_stats`, the Python cross-check and a throughput benchmark on the dev day. It gets pushed to GitHub as a public repo. After that, the schedule below resumes, and whatever M0/M1 items the sprint skipped (CI on both operating systems, `itch_filter`, ticker selection) are finished in week 1.

Decided 2026-11-29:

| Decision | Choice |
|---|---|
| Time budget | 15–20 hrs/week |
| Schedule | 14 weeks (Nov 30, 2026 – Mar 7, 2027). Core is public by **Jan 17, 2027**; everything is done by **Feb 28**, with week 14 as buffer |
| Weighting | 75% developer / 25% researcher |
| Build/test | CMake (with presets), GoogleTest, Google Benchmark, ASan/UBSan, clang-format/clang-tidy, GitHub Actions CI on macOS + Ubuntu |
| Python | `uv` + `pyproject.toml`, pytest, numpy/pandas, statsmodels, matplotlib |
| C++ → Python link | **File output.** C++ writes fixed-width little-endian binary records with a JSON schema file next to them. Python reads them with `numpy.memmap` and can convert to Parquet. Reasons: no ABI or build coupling, every research result can be rerun from saved files, and the verification step can compare files byte for byte. pybind11 can be added later if it's needed. |
| Primary hardware | Apple M3 (4 performance + 4 efficiency cores), 24 GB RAM, macOS (Darwin 24.6), Apple clang 17, CMake 4.4. About 217 GB of free disk. |

## Data (checked 2026-11-29 at emi.nasdaq.com/ITCH/Nasdaq ITCH/)

The folder holds ITCH 5.0 day files. The newer ones are named `S{MMDDYY}-v50.txt.gz`. One useful block of days:

| File | Date (from filename) | Compressed size | Role |
|---|---|---|---|
| S112825-v50.txt.gz | Fri 2025-11-28 (half day after Thanksgiving) | 4.7 GB | **Dev file**: parser and book development and the first verification. Excluded from research because it's a half day. |
| S120825 … S121225 | Mon–Fri 2025-12-08 → 12-12 | 7.9–12.6 GB each | **Research train** (5 days) |
| S121625 | Tue 2025-12-16 | 11.7 GB | **Research validation** (model and parameter choice) |
| S121725, S121825 | Wed–Thu 2025-12-17, 12-18 | 12.8, 11.9 GB | **Research test**: opened once, after the pre-registration (step 5.1) is frozen |

Caveats to confirm in M0:
- The dates come from the filenames. Confirm them against the file contents (system event messages, and stock directory messages that match the date).
- The newer files have `.done` markers but no `.md5sum`. Record our own SHA-256 and byte size at download time in `data/MANIFEST.md`.
- About 100 GB compressed for all nine days. See **Storage and deletion policy** below: they never all sit on disk at once, and everything can be deleted once the project is done.
- Get the official TotalView-ITCH 5.0 specification PDF from nasdaqtrader.com and record its version and date in `docs/DESIGN.md`.

## Storage and deletion policy (added 2026-11-29)

Goal: all downloaded market data can be deleted with one command once the project is finished, and the GitHub repo still holds every result and stays reproducible.

1. **One place for bulky data.** Every large file lives under `data/raw/` (downloaded `.gz` files and their uncompressed `.bin` files) or `data/derived/` (per-ticker filtered ITCH subsets, book-event files, feature files). Both are gitignored. Nothing large goes anywhere else: no copies in `results/`, temp folders or notebooks.
2. **Small, committed outputs.** Anything the README, results log or research report cites is saved as a small file under `results/` or `research/reports/` and committed: digests, benchmark logs, regression tables, figures, and per-ticker summary statistics. Rule of thumb: under 5 MB per file.
3. **Low peak disk use.** Process one research day at a time: download → `itch_filter` to the chosen tickers → keep the filtered subset in `data/derived/` → delete that day's `.gz`. At most two full raw days stay on disk at once (the dev day plus one other, for benchmarks). Expected peak is about 30 GB, not 100 GB.
4. **Reproducible after deletion.** `data/MANIFEST.md` records the name, URL, byte size and SHA-256 of every downloaded file. `scripts/download_itch.sh` plus the scripts that rebuild `data/derived/` reproduce all of it from scratch.
5. **Deleting.** `scripts/cleanup_data.sh` is a dry run by default. It lists what would be deleted and its size, and refuses to delete unless every result file the results log cites exists and is committed. It only deletes with `--yes`, and only `data/raw/` and `data/derived/`. Code, `results/` and the manifest are never touched.
6. **Before final deletion (M6 checklist):** run the final benchmarks, rerun them on AC power, commit every result file, push, then run `scripts/cleanup_data.sh --yes`.

**Tickers:** don't pick them by gut feel. In M1, run `itch_stats` over the dev day to get the message count, average spread in ticks and add/cancel ratio for each stock. Then choose about 6 names that cover both **large-tick** stocks (spread usually 1 tick, where queue dynamics dominate and OFI is most meaningful) and **small-tick** stocks (wide spreads in ticks). Likely candidates include AAPL, MSFT, NVDA, AMD, INTC and QQQ, but the measured stats decide.

## Repo layout

```
Quant_Project/
├── CMakeLists.txt, CMakePresets.json     # presets: debug, release, asan, ubsan, bench
├── cpp/
│   ├── include/lob/
│   │   ├── itch/      messages.hpp, parser.hpp, endian.hpp
│   │   ├── book/      order_book.hpp, price_levels.hpp, order_index.hpp
│   │   ├── mem/       pool.hpp                       # free-list object pool
│   │   ├── match/     engine.hpp                     # price-time matching engine
│   │   ├── sim/       simulator.hpp, queue_model.hpp
│   │   └── io/        record_writer.hpp              # binary records + JSON schema
│   ├── src/                                          # matching .cpp files
│   ├── apps/          itch_stats, itch_filter, book_replay, sim_run
│   ├── tests/         unit/, golden/, property/      # GoogleTest
│   ├── bench/         micro/ (Google Benchmark), e2e/ (full-day harness)
│   └── fuzz/          parser_fuzz.cpp, book_fuzz.cpp # libFuzzer (Homebrew LLVM or Linux CI)
├── python/
│   ├── pyproject.toml
│   ├── lobref/        decoder.py, ref_book.py, readers.py   # independent reference implementation
│   ├── research/      features.py, ofi.py, evaluate.py, costs.py
│   └── tests/
├── research/
│   ├── prereg/        EVAL_PLAN.md                   # frozen before test data is touched
│   └── reports/       generated figures + tables
├── scripts/           download_itch.sh, run_bench.sh, verify_day.sh, record_result.py
├── docs/              DESIGN.md, VERIFICATION.md, BENCHMARKING.md, HARDWARE.md
├── data/              (gitignored) raw/, filtered/, derived/ ; MANIFEST.md is committed
├── RESULTS_LOG.md     # append-only log of every measured number
├── PLAN.md
└── .github/workflows/ci.yml
```

## Benchmarking rules (apply to every number)

- Release build with `-O3 -mcpu=apple-m3` (and `-march=native` on Linux). The exact flags and compiler version go in each log entry.
- **Throughput:** measure with the input file already in the page cache (memory-mapped and pre-touched), so parse speed isn't measured as disk speed. Report end-to-end throughput from `.gz` separately and label it that way.
- **Latency:** per-message percentiles (p50/p99/p99.9) come from a low-overhead timer (`cntvct_el0` / `mach_absolute_time`). The timer's own overhead is measured and reported. If it's too large relative to the operation being timed, report batch-amortized ns/msg instead and say so.
- At least 10 runs per measurement. Report the median plus the min and max. Close other apps, keep the laptop plugged in and Low Power Mode off, and run at user-interactive QoS. **macOS can't pin a thread to a core**, so note this in HARDWARE.md as a source of noise.
- Linux CI numbers (shared VMs) are a secondary hardware row, labeled noisy, and never used in resume bullets.
- Every speedup claim compares two measured rows of the same harness on the same hardware. If an optimization doesn't help, it goes in the log as a non-result, as you did with MiniSat.

---

## Milestones

Each milestone has weekly goals, a **Done when** definition (pass/fail checks), and **measured outputs** (what goes into RESULTS_LOG.md).

### M0. Foundation (Week 1: Nov 30 – Dec 6)
- `git init`, create the layout, CMake presets, GoogleTest and Google Benchmark through FetchContent, CI on macOS + Ubuntu running the debug, asan and ubsan builds and the tests.
- `download_itch.sh` with resume support. Download the dev day and one train day, and record size and SHA-256.
- Read the ITCH 5.0 spec. Write the message table (type, length, fields) into DESIGN.md.
- Write HARDWARE.md and set up the RESULTS_LOG.md template plus `record_result.py`, which adds a row with the commit hash, command and hardware automatically.

**Done when:** CI passes on both operating systems, the data manifest lists the files with hashes, and a placeholder benchmark runs and logs through `record_result.py`.
**Measured outputs:** none yet. Hardware is recorded.

### M1. ITCH parser (Weeks 2–3: Dec 7 – Dec 20; week 3 is probably finals, so keep it light)
- Wk 2: zero-copy parser over an mmap'd buffer, length-prefix framing, big-endian decoding, 6-byte timestamps, and every 5.0 message type as a packed struct with a visitor/callback dispatch. Golden tests: hand-built byte fixtures for each message type, written from the spec.
- Wk 2: `lobref/decoder.py`, a deliberately simple Python `struct` decoder written independently from the C++.
- Wk 3: `itch_stats` (counts per type and per stock) and `itch_filter` (stock-locate subset plus system and directory messages). Throughput benchmarks. Pick the tickers.

**Done when:** on the full dev day, the C++ and Python per-type counts and per-stock counts match exactly. There are zero unknown types and zero framing errors. The filtered files re-parse to the same per-stock counts.
**Measured outputs:** messages/day by type; parse throughput in msgs/s and GB/s, from page cache and from `.gz`; the ticker stats table.

### M2. Order book reconstruction (Weeks 4–5: Dec 21 – Jan 3)
- Handle A/F (add), E (execute), C (execute at a different price), X (partial cancel), D (delete), U (replace = delete + new ref, which loses queue priority), and P/Q/B (trades that don't change the book, recorded for checks). Keep one book per stock locate.
- **Data structure ablations.** Every row is measured on the same harness:
  - Order index: `std::unordered_map` (baseline) → open-addressing hash → direct-indexed vector by order ref, if the reference-number range allows it.
  - Price levels: `std::map` (baseline) → sorted vector with best price at the back → tick-indexed array with a sliding window.
  - Orders: `new`/`delete` (baseline) → free-list pool. Each level keeps an intrusive FIFO, which is needed for queue position in M4.
- Output: L1 and top-N snapshots plus a book-event stream as binary records.
- Invariants checked in debug builds: no negative share counts, every level total equals the sum of its orders, no crossed book in continuous trading. Any exception is logged with its message offset.

**Done when:** the dev day and one full train day replay for all symbols with zero invariant violations, and the ablation table is complete.
**Measured outputs:** full-day all-symbol replay throughput; ns/update p50/p99/p99.9 for each message type; peak RSS; the ablation table (baseline vs each variant, with speedup ratios).

### M3. Verification (Weeks 6–7: Jan 4 – Jan 17) ← **core public checkpoint**
- `lobref/ref_book.py`: an obviously correct reference book (dicts and sorted containers, no optimization).
- **Differential test, every message:** for the chosen tickers over a full day, the C++ code writes a digest of the book state after every message (a hash of the top-N levels plus the touched order). Python recomputes it, and the first mismatch stops the run with full context.
- **Differential test, all symbols:** compare full-book snapshots every N messages for the whole dev day.
- **Execution consistency:** every E/C hits a resting order with enough shares; executed volume per stock matches between C++ and Python; P (hidden) executions are tracked separately.
- **Property tests:** random valid add/cancel/execute/replace sequences (including edge cases: replace to the same price, execute the exact remainder, delete after partial execution, levels emptying and reforming, very large order refs) run against the reference book.
- **Fuzzing:** libFuzzer on the parser (truncated, oversized and corrupted lengths) and on the book's op stream, under ASan and UBSan.
- README v1 covers design, verification method, benchmarks with hardware, and limits. Make the repo public.

**Done when:** zero mismatches across the dev day plus at least one train day, the fuzzers have run for the recorded duration with zero crashes, CI is clean under the sanitizers, and README v1 is published.
**Measured outputs:** messages verified (per-message and snapshot modes); property-test cases run; fuzz CPU-hours and executions; any bugs the verification found (these are worth logging).

### M4. Matching engine, execution simulator and execution algorithms (expanded 2026-11-29)

Expanded to cover **algo dev / execution** roles as well as quant dev and quant research. The additions come from job-posting research on 2026-11-29 (summary in `docs/ROLE_SKILLS.md`). Recurring asks:
- order management and the order lifecycle
- execution algorithms (benchmark tracking: TWAP, VWAP, POV, implementation shortfall)
- simulation and backtesting of strategies
- market microstructure and order types
- risk and compliance controls in the order flow
- low latency and performance
- event-driven design
- test automation.

Everything below uses the same replayed Nasdaq day and the M2 book, so it extends the project rather than bolting on a second one.

**4a. Matching engine.** A standalone price-time matching engine: limit, market and IOC orders, cancel and replace, partial fills, and a documented self-match rule. Unit tests, plus property tests against a naive O(n) matcher. Benchmark order-to-fill latency (p50/p99) and throughput on a synthetic order stream.

**4b. Event-driven simulator.** A single-threaded, deterministic event loop that merges replayed ITCH events with strategy events in timestamp order:
- market data → strategy callback → order → exchange ack/fill → strategy.
- A configurable **latency model** covers market-data delay and order-entry delay.
- **Queue-position model (revised 2026-11-30 during implementation):** ITCH identifies every order, so the orders ahead of a shadow order are known **exactly**, and cancels, replaces and executions of those specific orders move it forward. The three cancel assumptions in the original plan only matter for aggregated (L2) data, so they're replaced by three **fill models** that bound the uncertainty left: whether a real aggressor would have traded with us.
  - `queue`: the main model.
  - `trade-through`: pessimistic.
  - `touch`: optimistic.

  Every result is reported under all three. Model rules were checked on the real day: plain executions are FIFO 99.79% of the time; `C` executions (executed at a price other than the displayed one) are not FIFO and never fill shadow orders; and replace = new arrival fits the data best.
- **Determinism:** the same input, config and seed give a byte-identical event log, checked by hash.

**4c. Order management and pre-trade risk.**
- A strategy-side **order state machine**: PendingNew → Acked → PartiallyFilled → Filled, Cancelled or Rejected, plus a PendingCancel state, with every illegal transition rejected and tested. *(Done 2026-11-30. There's no PendingReplace state because the simulator has no native replace, so a replace is cancel + new order.)*
- **Pre-trade risk checks:** maximum order size, maximum position, a price band around the current BBO, a message-rate throttle and a kill switch. Each check has tests that try to breach it.
- An **audit log** of every order state change (binary records), from which every trade can be reconstructed.

**4d. Execution algorithms.** Each one works a parent order, e.g. buy N shares within a time window:
- **TWAP:** equal slices on a fixed schedule.
- **POV:** a target fraction of the volume traded so far.
- **Passive-then-aggressive (IS-style):** rest at the touch and cross the spread as the deadline nears or the price drifts, with an urgency parameter.
- **VWAP:** follows a volume curve estimated from a **different** day, never the day being traded, to avoid look-ahead. It needs a second downloaded day, so it lands once the M5 data is in.

*(Done 2026-11-30: TWAP, POV and passive-then-aggressive, run on 100 saved parents under all three fill models at 0 and 1 ms; R-050, R-051; rules in docs/DESIGN.md §6. Aggressive children may walk the book up to `take_bps` through the touch, and the far touch excludes shares the strategy already took. Both were added after the first full-day run showed TWAP stuck on thin top-of-book levels.)*

*(VWAP done 2026-12-02, R-069 and R-070.)*
- It ran on a full M5 day (2025-12-12) with curves from the 4 earlier days, alongside TWAP, POV and PA on 100 new parents in the 9 M5 tickers.
- The original dev-day parents can't be used: 4 of their names aren't in the filtered M5 files, and the dev day is a half day.
- Cost vs interval VWAP: VWAP +0.35 bps against TWAP's +0.54. The paired difference is −0.19 [−0.44, 0.08] bps, so the two are not distinguishable on one day.

**4e. Transaction cost analysis (Python, from the audit log).** *(Done 2026-11-30: `python/lobref/tca.py`; R-053 to R-055; method in docs/DESIGN.md §7.)* Measured per parent order:
- implementation shortfall vs the arrival mid
- slippage vs interval VWAP
- spread paid, fill rate, passive fill share
- the opportunity cost of unfilled shares.

Each algorithm runs on the same randomized set of parent orders (fixed seed; symbols, times and sizes drawn once and saved). Comparisons use confidence intervals, and every comparison is repeated under all three fill models and at least two latency settings.

**Checks (Done when all pass):**
- With zero strategy orders, the replay matches M2 byte for byte.
- An order at a level that never trades never fills.
- *(Restated 2026-11-30: the original "fills never exceed the volume traded at that level" can't hold for crossing fills, which by design come from orders that rested rather than traded.)* Fills are conserved and causal. Every passive fill is traced to one real message:
  - execution fills (same side, at our price or through it) never exceed the executed shares
  - crossing fills never exceed the incoming order's shares
  - aggressive fills never exceed the displayed liquidity within the limit
  - nothing fills while halted
  - an order's fills plus its cancelled shares equal its size.

  This is checked by a property test over random order flow and random strategies, under every fill model.
- Position always equals the sum of fills. No risk limit is ever exceeded, which is a property test over random strategies.
- Every illegal state transition is rejected.
- Determinism hash is equal across reruns.
- The TCA numbers recompute from the audit log (fills) plus the per-parent results file (market benchmarks: arrival quote, interval volume and notional), with no other input.

**Measured outputs:**
- matching engine p50/p99 latency and throughput
- simulator replay speed (events/s)
- tick-to-order latency of the strategy callback path
- fill-rate sensitivity to the fill model and latency
- per-algorithm implementation shortfall, fill rate and passive share, with CIs.

**Stretch (only if time allows; each is listed in postings but isn't central):**
- a minimal FIX 4.2 tag=value encoder/decoder for NewOrderSingle, OrderCancelRequest and ExecutionReport at the order gateway
- a separate market-data thread feeding the strategy through a lock-free single-producer single-consumer queue, benchmarked against the single-threaded design.

**Not covered, and stated as a limitation:**
- smart order routing and multi-venue execution (the data is Nasdaq only)
- market impact of the simulated orders on other participants.

**Estimated effort:** about 9–13 h, up from 5–8 h before the expansion.

### M5. Signal research (Weeks 11–12: Feb 8 – Feb 21)
- **5.1 Pre-register first** (`research/prereg/EVAL_PLAN.md`, committed before any validation or test day is loaded). It fixes:
  - the OFI definition (Cont, Kukanov and Stoikov best-level OFI, possibly with multi-level as a declared extension)
  - horizons (for example 1s, 10s and 60s clock time, and an event-time variant)
  - the regression specs
  - metrics: out-of-sample R², information coefficient, hit rate
  - a block bootstrap over time for confidence intervals
  - the cost model: half-spread crossing plus Nasdaq's published fee/rebate schedule, with the source cited
  - the decision rule.
- **5.2 Replicate the contemporaneous relationship** from the paper (OFI vs Δmid in the same interval) on train days. It's a sanity check: it should be strong, and if it isn't, something upstream is wrong.
- **5.3 Test the predictive version:** lagged OFI → future Δmid. Fit on train, tune on validation, then run on test **once**.
- **5.4 Trade it:** a simple threshold strategy run through the M4 simulator, net of costs, under all three queue assumptions.
- Expect the predictive edge net of costs to be small or negative. That's fine, and it gets reported as measured.

*(Started 2026-12-01: tickers chosen on the dev day (R-056), per-ticker filter verified (R-057), evaluation plan committed in research/prereg/EVAL_PLAN.md.)*

*(Done 2026-12-02. Test days used once, at commit `81b7c96`; R-056 to R-068; method in docs/DESIGN.md §8.)*
- **5.2 gate passed** (R-061): β > 0 in 45 of 45 ticker-days, median R² 0.49 at 10 s.
- **5.3 primary result: not shown** (R-066). The pooled test out-of-sample R² at 10 s is −0.0001 [−0.0003, 0.0001].
- **5.4: not profitable** (R-067). Primary configuration: 4 trades, −$13.65 net per trade [−$41.45, +$2.99].
- **Post-test audit** (R-068): every number recomputed independently. Two implementation details (spread sampling, hold timing) are recorded as deviations; neither changes any trade.

**Done when:** the pre-registration commit is dated before the first test-day load (provable from git history), the test-day results are reported exactly once, every figure is generated by a script from saved files, and the report states the limits.
**Measured outputs:** contemporaneous R² by ticker; out-of-sample R², IC and hit rate with CIs by horizon; net P&L and Sharpe after costs, with CIs, per queue assumption.

### M6. Writeup + polish (Week 13: Feb 22 – Feb 28), buffer (Week 14: Mar 1 – Mar 7)
- README final version: architecture diagram, benchmark tables with hardware, verification summary, research results, and a **limitations** section. It should cover at least:
  - Nasdaq-only BBO, not NBBO
  - hidden liquidity is invisible
  - no market impact from simulated orders
  - 2 test days is a small sample
  - macOS benchmarking noise.
- Turn RESULTS_LOG.md into resume bullets. Each number cites its log entry ID.
- **Data cleanup:** go through the pre-deletion checklist in the storage policy, then run `scripts/cleanup_data.sh --yes`.
- Stretch (after week 14, optional): Coinbase "full" channel ingestion, Linux bare-metal benchmark numbers, multi-level OFI.

*(Writeup done 2026-12-02.)*
- README rewritten: key results, architecture diagram, figures generated by `scripts/make_figures.py` from committed result files, a verification summary and grouped limitations.
- Resume bullets in docs/RESUME_BULLETS.md, each citing its log rows.
- Final reproduction on AC power (R-072): every correctness result is identical. The book benchmarks ran 12–16% slower than R-024, and both are reported.
- Data cleanup waits for the owner's go-ahead.

## Effort split check
Weeks 1–10 and 13 are about 75% developer work. Weeks 11–12 plus the queue-model design are about 25% research. That matches the 75/25 target.

Updated 2026-11-29: the expanded M4 adds an **algo dev / execution** track (order management, pre-trade risk, execution algorithms, TCA). That work is developer-side, but it's applied to trading decisions, and the TCA part is measurement-heavy, much like research. The project now targets quant dev, algo dev and quant research roles. See docs/ROLE_SKILLS.md.

## Resume bullet templates (numbers filled ONLY from RESULTS_LOG)
- *Dev:* "Built a C++ NASDAQ ITCH 5.0 parser and order-level book; replays a full trading day (`[msgs]` messages, all symbols) at `[X]` M msgs/s, with `[p50/p99]` ns per update on `[hardware]`; `[Y]`× faster than the STL baseline from data-structure and allocator changes."
- *Verification:* "Verified against an independent Python reference book after every one of `[N]` messages (0 mismatches), plus property tests and `[H]` CPU-hours of fuzzing under ASan/UBSan."
- *Research:* "Pre-registered an out-of-sample test of order-flow imbalance on `[k]` held-out days: contemporaneous R² `[a]`, predictive R² `[b]`, net P&L `[c]` after spread and fees under a queue-position fill model."
