# Resume bullets

Every number is copied from [RESULTS_LOG.md](../RESULTS_LOG.md); the row IDs are in brackets. Keep the IDs next to the bullets while editing, so a changed or rerun measurement can be traced. The hardware for all timings is an Apple M3 MacBook Air ([HARDWARE.md](HARDWARE.md)).

## Quant developer

- Built a C++20 Nasdaq TotalView-ITCH 5.0 parser and an order-level limit order book for every symbol. The parser decodes a real trading day (353M messages) at **~120M messages/s** in memory [R-017, R-021, R-072]. The book applies updates at **160 ns/message, p50 83 ns**, **2.5× faster** than an STL baseline, using pooled orders, an open-addressing order index and sorted-vector price levels [R-025, R-072; the faster earlier run, 138 ns and 2.6×, is R-024].
- Verified the parser and book against independently written Python references:
  - exact match on every decoded field of 353M messages
  - exact match on the top 5 book levels of all **12,056 symbols** after each of **343M updates**
  - fuzzing under ASan/UBSan, including coverage-guided libFuzzer in CI, with 0 failures

  [R-017, R-030, R-031, R-033]
- Built a price-time matching engine (**~40 ns/op, p99 167 ns**), identical to a naive reference matcher on 160K operations and 100K fuzzed streams [R-034, R-035, R-036, R-037, R-072].
- Built an event-driven execution simulator that replays the real day with exact queue positions, under three fill models and configurable latency. Measured that **99.79%** of plain displayed executions are FIFO, which supports the queue model [R-039, R-040].

## Algo developer / execution

- Built an order management system:
  - an order state machine
  - pre-trade risk checks: order size, worst-case position including open orders, price band, throttle and kill switch
  - a binary audit log that rebuilds every fill and position

  Random-strategy property tests found **0 limit breaches**, and a separately written Python reader agrees with the C++ state [R-047, R-048].
- Implemented TWAP, POV, passive-then-aggressive and VWAP execution algorithms. The VWAP volume curve comes only from earlier days. A property test over 288 random runs found 0 over-committed parents. On a full day, every parent filled under all 3 fill models and both latencies [R-069, R-070].
- Built a transaction cost analysis that rebuilds every fill from the audit log: implementation shortfall, a spread/timing decomposition, and slippage vs interval VWAP, with paired bootstrap CIs. Passive-then-aggressive pays **0.60 bps less spread** than TWAP, but **no algorithm is distinguishable on total cost** from one day [R-054].

## Quant research

- Pre-registered an out-of-sample test of order-flow imbalance on 9 Nasdaq stocks, committed before any validation or test data was loaded.
  - OFI explains a **median R² of 0.49** of same-interval 10 s mid changes [R-061].
  - Its out-of-sample predictive R² on **2 held-out days** was **−0.0001 [−0.0003, 0.0001]** [R-066].
  - A threshold strategy run through the simulator **lost $13.65 per trade** after spread and fees [R-067].
  - Reported as a negative result, with an independent post-test audit [R-068].
