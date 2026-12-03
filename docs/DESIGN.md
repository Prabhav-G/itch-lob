# Design notes

## 1. ITCH parser
See the README. In short: zero-copy over mmap or chunk buffers, strict validation of length against type, and static dispatch through a template handler.

## 2. Order book (M2)

### What it has to do
It rebuilds the full **order-level** book for every symbol (about 12k stock locates) from add, execute, cancel, delete and replace messages.

On the dev day (Nov 28, 2025, half day):
- 130.2M adds, 123.3M deletes, 76.4M replaces, 8.6M executions (E + C) and 4.9M cancels (X).
- Up to **5.1M orders live at once**.
- Every order is gone by end of day.

### ITCH semantics
| Msg | Effect |
|---|---|
| A / F | add an order at the back of its price level's FIFO |
| E | execute N shares of a resting order; remove it if shares reach 0 |
| C | execute at a price different from the order's display price. The book effect is the same as E: shares come off the resting order. |
| X | cancel N shares; remove the order if shares reach 0 |
| D | remove the order |
| U | replace = remove the original, then add a new reference number at the new price and shares on the same side. The new order goes to the back of the queue, so it loses time priority even at the same price. |
| P / Q / B | non-displayed trade, cross, broken trade. These don't change the visible book and are counted. |

Anomalies are **counted, never silently ignored**:
- an unknown reference number
- a duplicate reference number
- executing or cancelling more shares than are resting
- a side other than B or S
- a message whose locate differs from its order's locate.

On the dev day **every anomaly counter is 0**.

### Crossed books
The crossed check runs after every add and replace, the only updates that can make a book cross. 102,856 of them left a symbol's book with best bid > best ask, and 87 left it locked (best bid = best ask). Every crossed case is accounted for (`results/raw/m2/book_replay_baseline.txt`). The 87 locked cases haven't been broken down yet.
- 99.8% happened while the symbol was halted (`H`), paused (`P`, a volatility pause) or in quotation-only mode (`Q`), according to `H` (Stock Trading Action) messages. Orders accumulate in those states without matching.
- The remaining 199 happened within 10 ms of the symbol resuming to `T` from a volatility pause (`P`), before the reopening cross executed (R-028).
- Only 31 symbols are involved, the most frequent being small caps (SMX has 83,820). None happened during uninterrupted trading, meaning more than 10 ms after a resume.

### Implementations (ablation)
| ID | Order index | Price levels | Orders / queue |
|---|---|---|---|
| `std` (baseline) | `std::unordered_map<ref, OrderRec>` | `std::map` per side | `std::list<ref>` per level, iterator stored in the order |
| `pool` | `std::unordered_map<ref, slot>` | `std::map` per side | one pooled `std::vector<Order>` with a free list; an intrusive doubly linked FIFO within each level |
| `open` | open addressing, linear probing, backward-shift delete, load factor ≤ 0.5 | `std::map` | pooled intrusive |
| `vec` | open addressing | sorted `std::vector` per side, **best price at the back** | pooled intrusive |

Why each change should help:
- **Pool and intrusive FIFO.** No heap allocation per order and no separate list node: the queue links live inside the order record.
- **Open addressing.** The index is the hottest structure: every E, X, D and U looks a reference up. A flat table avoids the pointer-chasing bucket chains of `std::unordered_map`. Backward-shift deletion matters because about 1 in 3 messages deletes a key, and tombstones would pile up.
- **Sorted vector with best at the back.** Most activity happens near the touch. A short scan from the back finds the level, and inserting or erasing near the back moves few elements. A `std::map` node is about 64 bytes and costs a pointer chase per level visited.

### How the implementations are checked against each other
1. **Unit tests** cover each semantic in the table above, the anomalies, FIFO order after replace, and independence across locates.
2. **Property test:** random streams compared against a brute-force model that rebuilds every level from a plain map of references.
3. **Differential test:** all four implementations run on random multi-symbol streams with wide price ranges and injected anomalies. They must produce the same top-of-book hash after every message, the same counters and errors, and pass the full invariant check.
4. **Full-day differential:** all four agree on the top-of-book hash after every one of the 343,399,559 book-changing messages of the dev day.
5. **Mid-day invariant checks** (including strict price-level ordering, R-029): the full consistency check runs after every 1 GiB chunk of the day, while millions of orders are live. An end-of-day check alone proves little, because the book is empty by then. Tests confirm that the checker does fail on corrupted level totals, order shares, index entries and queue links.

### Results and trade-offs
On full-day throughput, each step helps (R-024): pool 1.22×, then open addressing 2.04×, then sorted-vector levels 2.63× over the baseline. The open-addressing index is the biggest single win, which fits it being the structure every E, X, D and U message has to look up.

Throughput isn't the whole picture, though (R-025). `vec` has the best median (83 ns), but its p99.9 (1,833 ns) is worse than `open`'s (1,208 ns), mainly on adds and replaces. Inserting a new price level into a deep book shifts the elements behind it. So which one to pick depends on the goal: `vec` for bulk replay throughput, `open` if tail latency matters.

The worst single messages, 63–345 ms, all on adds (R-026), line up with the hash index resizing while millions of orders are live. Timed alone, the resize-triggering insert takes 34–49 ms. The roughly 340 ms maxima for `std` and `pool` are larger than that and aren't fully explained. Pre-sizing the index from a prior day's peak would remove the resize from the hot path.

The **independent** reference check is still to come in M3. A separately written Python book will be compared after every message, so this isn't only C++ checking C++.

## 3. Matching engine (M4a)

`cpp/include/lob/match/engine.hpp` is a single-symbol, price-time priority matching engine.

| Rule | Behavior |
|---|---|
| Priority | better price first; at equal price, earlier arrival |
| Trade price | the **resting** order's price |
| Limit | trades while marketable; the remainder rests |
| IOC | limit price; the remainder is cancelled and never rests |
| Market | no price limit; the remainder is cancelled |
| Self-match prevention | if the best contra order has the same non-zero owner, the **incoming** order's remainder is cancelled ("cancel newest") |
| Replace | same price with size ≤ remaining keeps time priority. Any price change or size increase re-enters the order at the back of the queue as a new limit order with the same id, and it may trade immediately. |
| Rejects | duplicate id (one currently resting), zero quantity, zero price on a limit or IOC order, unknown id on cancel or replace |

Every outcome is reported through a sink callback: Ack, Reject, Fill (one per side of each trade), Cancelled and Replaced.

**Data structures** are the ones M2 measured: pooled orders with intrusive FIFO links, an open-addressing id index, and sorted-vector price levels with the best price at the back. The sorted-vector levels had the best throughput in M2. M2 also found they have a worse p99.9 than `std::map` levels on the real day. Whether that matters here, where about 3,000 orders are resting at the end of the synthetic flow, hasn't been measured with a `std::map` variant of the engine.

**Correctness:**
- **Property test:** random streams must produce a report sequence identical to a naive matcher, which scans every resting order to find the best one and shares no data structures with the engine. Invariants are checked after every operation, including that the resting book is never crossed.
- **Mutation check:** two seeded bugs, trading at the incoming price and removing self-match prevention, both fail the tests (R-034).

**Benchmark flow:** the synthetic flow is generated while a live engine runs alongside, so every cancel and replace targets an order that's actually resting. An earlier version tracked live orders only approximately: 23% of its operations were cheap unknown-id rejects, and stale orders piled up in the book. Both effects distorted the timing, so that version wasn't used for any logged number.

## 4. Execution simulator (M4b)

`cpp/include/lob/sim/sim.hpp` replays a real ITCH day through the order book and lets a strategy place **shadow orders**. These never enter the replayed book, so history isn't changed. Their fills are inferred from what the real market did.

**Clock.** ITCH timestamps drive the clock. Simulator events (order arrivals at the exchange, report deliveries and timers) are ordered by (time, sequence) and interleaved with the replay, which makes runs deterministic. Latency has two parts: the delay from decision to exchange arrival, and the delay from an exchange event to the strategy finding out.

**Queue position is exact.** ITCH identifies every order, so when a shadow order rests, the real orders ahead of it are recorded by reference number. Their cancels, replaces and executions move the shadow order forward exactly. The "cancel assumptions" that queue models need for aggregated L2 data aren't needed here.

**What is modeled, and how it was checked on the real day:**

| Rule | Evidence |
|---|---|
| An execution at our price on an order *behind* us, or at a worse price, would have hit us first (queue model) | plain `E` executions follow displayed FIFO 99.79% of the time (R-039) |
| Executions at a price different from the display price (`C`) never fill us | 88% of them are out of FIFO order (R-039). Letting them fill was a bug found by the queue-model sanity counter, which went from 35 to 0 once fixed (R-040). |
| A replace (`U`) loses time priority | the ITCH spec doesn't say; of three hypotheses, this one fits the day best (R-039) |
| A real opposite order that *rests* at a price crossing ours fills us only if nothing real is ahead of us | if orders were still ahead, nothing traded (locked book or auction), so we shouldn't either |
| No fills while a symbol is halted | trading state from `H` messages |
| Aggressive shadow orders take displayed liquidity once | shares taken from each real order are remembered until it leaves the book |

**Fill models** bound the one uncertainty left, whether a real aggressor would have traded with us:
- `trade-through`: pessimistic, fills only on executions at a worse price than ours
- `queue`: main model
- `touch`: optimistic, ignores the queue.

On a probe of 800 passive orders, these give 81.3%, 87.9% and 89.0% of shares filled (R-041, corrected in R-049: the first trade-through figure, 81.6%, predates self-match prevention).

**Self-match prevention:** an incoming shadow order that would cross one of the strategy's own resting shadow orders is cancelled ("cancel newest", as in the matching engine) and counted.

**Not modeled:**
- market impact of shadow orders on other participants
- hidden, reserve and midpoint liquidity
- venues other than Nasdaq
- the reopening auction after a halt.
- Our own consumption of a real order isn't subtracted from the queue ahead of a later passive shadow order resting behind that same real order. The result is conservative (it can fill later than it should). It only happens when a strategy takes liquidity at a level and then rests on the same side at that same level; one-sided execution algorithms don't do this. A shadow order resting through a halt isn't filled by the reopening cross, because cross executions can't be attributed to particular orders. It can still fill once continuous trading resumes. Likewise, a shadow order that arrives while the symbol is halted rests even if its price crosses the displayed book, and it doesn't sweep that liquidity when trading resumes; it fills only through later executions or crossing orders. There's also no ground truth for orders that never existed, so fill rates are model estimates bounded by the pessimistic and optimistic models.

## 5. Order management and pre-trade risk (M4c)

The order management system (`cpp/include/lob/oms/`) sits between a strategy and the simulator. Every order goes through pre-trade risk checks and a strict state machine, and every event goes into a binary audit log.

**State machine** (`order_state.hpp`): PendingNew → Acked → PartiallyFilled → Filled, plus PendingCancel, Cancelled and Rejected. It handles the races a real order flow has:
- a cancel sent before the ack arrives
- fills arriving while a cancel is pending
- a cancel rejected because the last fill, an IOC remainder or a reject got there first.

Any other (state, event) pair is illegal: it's counted and logged, and the state doesn't change. Fills always update positions, because the exchange's record is the truth. The transition function is tested against a hand-written truth table covering all 49 pairs.

**Risk checks**, run in order before an order reaches the exchange:

| Check | Rule |
|---|---|
| kill switch | blocks new orders; `kill()` also cancels every open order |
| bad order | zero quantity or price |
| order size | quantity ≤ `max_order_qty` |
| max open orders | open orders < `max_open_orders` |
| throttle | new orders + cancels in the last window < `max_msgs`. Cancels are counted but never blocked, because they reduce risk. |
| position | **worst case**: if this order and every open order on its side in the symbol filled, the absolute position would stay ≤ `max_position` |
| reference price | some quote must exist in the symbol |
| price band | price within `price_band_bps` of the mid (or of the one side present) |

**Audit log** (`audit_log.hpp`): 56-byte little-endian records, one per event: new, risk reject, ack, fill, cancel sent, cancelled, rejected, cancel rejected, illegal, kill. Each record carries the time, the ids, the price and quantity, the position and the state after the event. Positions and per-order fills can be rebuilt from the log alone. A separately written Python reader (`python/lobref/audit_log.py`) reproduces the C++ OMS's own state on a test scenario (R-048), and the TCA (§7) reads this log.

**Evidence** (R-047): a property test over random flow, random limits, random strategies and random kill-switch timing found 0 limit breaches, 0 illegal transitions and no orders after a kill, across 4,767 fills and 13,385 risk rejects. Three seeded bugs are each caught twice, by a targeted test and by the property test.

## 6. Execution algorithms (M4d)

`cpp/include/lob/algo/exec_algos.hpp` works **parent orders** ("sell 2,300 META between 09:45:13 and 09:55:13") by sending child orders through the OMS, so every child passes the risk checks and lands in the audit log, tagged with its parent's id.

| Algorithm | Rule |
|---|---|
| TWAP | N equal slices (default 20). At slice k the target is qty·(k+1)/N; the shortfall goes out as an aggressive IOC and anything unfilled carries to the next slice. |
| POV | Every check (default 1 s): target = rate/(1−rate) × market shares traded since the start, so our share of all volume, ours included, is `rate` (default 10%). Market volume is E + C + P executions; crosses and our own shadow fills aren't included. |
| Passive-then-aggressive (PA) | Rests one Day order at the near touch and re-pegs it when the touch moves, in either direction. Each check compares fills plus aggressive children still in flight with a linear schedule. It crosses only for the deficit beyond (1 − urgency)·qty, or for the whole deficit once the mid has moved more than `drift_bps` against it since arrival. The amount is recomputed when the passive child's cancel is confirmed. Before the M4d audit (R-052), in-flight crosses weren't counted, so with latency comparable to the check interval PA crossed the same deficit twice. Urgency 1 tracks the schedule; urgency 0 never crosses before the deadline. |
| VWAP | Every check (default 1 s): target = qty × (F(min(now + check, end)) − F(start)) / (F(end) − F(start)), i.e. the curve's share through the next check, the way TWAP sends each slice at its start, where F is the cumulative intraday volume curve of the same symbol estimated from **other** days (`volume_curve`: executed shares per minute, E + C + P as in the simulator's market volume, each day normalised, days averaged equally; linear within a minute). The shortfall goes out as an aggressive IOC. A parent with no curve, or with no historical volume in its window, is skipped and reported. The first full-day run targeted F(now) instead, which left every parent's last second to the post-deadline cleanup (0 of 100 complete by the deadline, R-069); the target was moved to the next check (R-070). |

**Rules shared by all four:**
- **Never over-committed.** A child is sized at most qty − filled − outstanding, where outstanding counts every child that isn't terminal yet, including pending cancels, which can still fill. PA cancels its passive child *before* crossing, and crosses once the cancel is confirmed. Parent ids must be unique and non-zero, since fills are attributed by id.
- **Aggressive children** are IOCs limited to `take_bps` (default 5) through the far touch, rounded to a whole cent toward the touch, so they can take several levels when the top is thin. The first version took the top level only. On the dev day that left TWAP with 29% of shares unfilled at the deadline, concentrated in high-priced names (META 41% filled by the deadline): their displayed top of book is often 1–40 shares.
- **The far touch excludes shares the strategy already took.** The simulator replays the real book, which doesn't know about our aggressive fills, so `Simulator::available()` returns the best contra level that still has untaken shares. Without it, a TWAP that emptied the best ask would keep sending IOCs at that level and fill nothing.
- **Nothing is sent** while the symbol isn't in continuous trading or the needed side of the book is empty.
- **At the deadline** every open child is cancelled. With cleanup on (default), up to 10 IOCs follow 100 ms apart, each limited to `sweep_bps` (default 20) through the far touch. Whatever is still unfilled is reported, and the TCA charges it as opportunity cost at the deadline mid (§7).
- **Market benchmarks** come from the simulator: the arrival bid/ask at the window start, and the cumulative traded volume and notional at the start and at the deadline (interval VWAP = Δnotional / Δvolume). The deadline snapshot is taken even when a parent finishes early, so the VWAP window is always [start, end]. E executions are valued at the resting order's price, C at their execution price, P at their price.

**Parent set** (`config/parents_dev_s1.csv`, from `scripts/make_parents.py --seed 1 --n 100`): 100 parents in 10 liquid names, side 50/50, size log-uniform 200–5,000 shares, windows of 5, 10 or 20 minutes starting 09:45–12:20. Parents in the same symbol never overlap; `exec_run` refuses a file where they do. Sizes are **not** scaled to each symbol's volume, because scaling with the same day's volume would use information not available before trading. Every algorithm runs on these same parents, so comparisons are paired.

**Outputs** (`exec_run`): the audit log (every child and fill) and a per-parent CSV (the parent, the market snapshots, and what was filled, when and how). The TCA (§7) recomputes everything from these two files; the CSV also carries the quote at the deadline and at each fill (R-053).

**Evidence** (R-050 to R-052):
- 16 tests, including a property test over 216 random runs: 3 algorithms × 3 fill models × 2 latencies on 12 random flows with halts. With random parameters it never over-commits a parent, never sends a child outside the parent's window or on the wrong side, and the audit log attributes every fill to its parent. Reruns are byte-identical.
- 10 planted bugs are each caught by the test written for that rule.
- A separately written Python checker (`python/lobref/exec_check.py`) rebuilds every parent's fills from the full-day audit logs and recomputes the summary costs. It agrees on all 18 runs, and CI repeats the check on the committed outputs.
- On the full day, every run leaves the replayed book hash unchanged, and every rerun is byte-identical.

**Limitations:**
- One day, 100 parents.
- No market impact: the replayed market doesn't react to our orders. Aggressive fills are therefore optimistic for large parents, and PA's passive fills depend on the fill model.
- Passive fills under the queue model come from R-039's FIFO evidence; the trade-through and touch models bracket them.
- VWAP's curve comes from 4 earlier days only (2025-12-08 to 12-11 for a run on 12-12); it isn't refit during the day.

## 7. Transaction cost analysis (M4e)

`python/lobref/tca.py` reads two files per run and nothing else:
- **The audit log**, for fills. Fill shares, notional, and the passive/aggressive split are rebuilt by `exec_check`, which must pass first: no over-commit, nothing outside a window, and log and CSV agree.
- **The results CSV**, for market benchmarks: the arrival quote, the quote at the deadline, interval volume and notional, and, per parent, the sum over fills of qty × (bid + ask) of the real book when the fill happened. The fill-time quote is taken before the message that caused the fill is applied (R-053).

**Per parent** (s = +1 buy, −1 sell; Q qty, F filled, U = Q − F; N fill notional; A arrival mid; E deadline mid; V interval VWAP; M = Σ qty × mid at fill):

| Measure | Definition |
|---|---|
| Implementation shortfall | s·((N − F·A) + U·(E − A)) / (Q·A); unfilled shares are charged at the deadline mid (opportunity cost) |
| Spread paid + timing | spread = s·(N − M)/(F·A), timing = s·(M/F − A)/A; they add up exactly to the cost of the filled shares |
| Effective half-spread, passive and aggressive | s·(N_k − M_k)/M_k per fill kind; negative means spread was earned |
| vs interval VWAP | s·(N/F − V)/V. The market VWAP never includes our fills, since shadow orders don't trade in the replay |
| Fill rate, by the end and by the deadline; passive share | |

**Statistics:**
- Run figures are share-weighted means, the weighting `exec_run` prints.
- Confidence intervals are 95% percentile bootstrap intervals (B = 10,000, seed 1), resampling the 100 parents.
- Every run uses the same resample indices, and algorithms are compared by per-parent paired differences on the same parents. Pairing removes the price moves common to both, which dominate single-run intervals (per-parent sd ≈ 14 bps).
- A bootstrap over symbols (resampling whole names) is reported alongside. On these runs it came out narrower, for no cause I could establish (buy and sell means within a symbol are uncorrelated). With 10 symbols it's imprecise, so the parent-level interval is the one quoted.

**What it found on the dev day (R-054, R-055):**
- **Total cost:** no algorithm is distinguishable from another on total cost. The paired intervals are about ±3 bps against differences under 1 bp.
- **Spread paid:** distinguishable. Passive-then-aggressive pays about 0.6 bps less spread than TWAP. The difference has the same sign under all three fill models.
- **PA's passive fills still don't earn the spread.** Measured against the real book's mid, their effective half-spread is +0.32 bps. Two reasons:
  - PA re-pegs only on its 1 s check. Most of its passive fills are crossing adds or trade-throughs, i.e. fills after the market has reached or passed a stale price.
  - The real book never contains our order. When the order sits inside the real spread, the measured mid is below a buy's price.

  Re-pegging every 10 ms cuts the half-spread to +0.07 [−0.02, 0.17] bps.

**Limitations:**
- One day, and every parent filled, so opportunity cost is tested only on synthetic cases.
- Costs are in bps of each parent's arrival mid, share-weighted across names priced about $38 to $646 at arrival.
- No market impact (§4, §6).

## 8. Order-flow imbalance research (M5)

The research question, the data split, every metric and both decision rules were fixed in advance in [research/prereg/EVAL_PLAN.md](../research/prereg/EVAL_PLAN.md) (commit `d0abfd0`). The two choices the validation day makes, the lookback w and the threshold θ, are in [research/prereg/CHOICES.md](../research/prereg/CHOICES.md), committed before the test days were downloaded. Deviations found afterwards are dated at the end of the plan.

**Data pipeline (per day):**
1. `scripts/download_itch.sh` downloads the day in segments that resume from the bytes on disk, and checks the size against the server's.
2. `itch_filter` keeps the 9 research tickers. `scripts/filter_day.sh` refuses the filtered file unless every ticker's top-of-book hash chain equals its chain on the full day.
3. `ofi_grid` (`lob/research/ofi.hpp`) writes one row per ticker-second. The row for t holds:
   - the quote after every message stamped ≤ t
   - the CKS OFI over (t − 1 s, t]
   - the depth and spread integrals over the valid-quote time in that second.
4. An independent Python reference (`lobref.ofi_ref`) builds the same grid from the M3 reference book. The day is used only if all 210,600 ticker-seconds agree (R-058, R-060, R-062, R-065).

**Analysis code:**
- `lobref.ofi_research` does the 5.2 contemporaneous regressions with Newey–West t-statistics.
- `lobref.ofi_predict` does 5.3:
  - the lagged-OFI regression and Campbell–Thompson out-of-sample R²
  - Spearman IC with average ranks
  - the moving-block bootstrap, with one block draw shared by all tickers.
- `lobref.ofi_strategy` builds the 5.4 signals offline from the frozen model and computes the P&L from the trades the simulator produced.

**Trading the signal (`lob/research/ofi_strategy.hpp`, `ofi_trade`).** The strategy is an `oms::Algo`, so every order passes the M4c risk checks and is written to the audit log.
- **Decision:** a timer at the decision time t. The simulator runs a timer at T after the first message stamped T, while the grid includes every message stamped T. The two differ only when several messages share that nanosecond, so every trade's decision quote is compared with the grid. None differed.
- **Entry:** a 100-share IOC up to 5 bps through the far touch.
- **Exit:**
  - Aggressive exit: the same kind of IOC 10 s after the decision, retried every 100 ms up to 10 times.
  - Passive exit: rest at the near touch, then cross.
  - Any shares still open after the retries are marked at the mid and reported separately.
- **Limits:** the OMS position limit is the trade size, so a second position in the same ticker is rejected before it reaches the market.
- **Checks on every run:** each trade's fills are rebuilt from the audit log by the Python reader.

**Verification:**
- Unit tests with planted bugs for each stage (R-058, R-059, R-063).
- The cross-checks above.
- A post-test audit (R-068):
  - an independent numpy-only recomputation of every 5.3 number and of the exact signal sets
  - a byte-for-byte rerun of all 8 grids
  - checks that the two deviations (spread sampling, hold timing) change no trade.

**What it found:**
- OFI explains about half of the same-interval mid change: median R² 0.49 at 10 s, β > 0 in 45 of 45 ticker-days (R-061).
- Lagged OFI predicts almost none of the next interval out of sample. The pooled test R² at 10 s is −0.0001 [−0.0003, 0.0001] (R-066).
- The threshold strategy lost money after costs on both the validation and the test days (R-064, R-067).
