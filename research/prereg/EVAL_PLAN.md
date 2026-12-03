# M5 evaluation plan (pre-registration)

Written 2026-12-01, and committed **before any validation or test day is downloaded**. The commit's date in git history is the proof. After this commit, the only things that can change are the choices this plan says the validation day makes (recorded in `research/prereg/CHOICES.md`, committed before any test day is downloaded) and dated entries under **Deviations** at the end. Every result is reported as measured, including null and negative ones.

## 1. Data

| Role | Days (Nasdaq TotalView-ITCH 5.0) | Loaded when |
|---|---|---|
| Ticker selection | 2025-11-28, the dev day (half day; not used for research) | already loaded |
| Train | 2025-12-08 to 12-12 (Mon–Fri, 5 days) | from now |
| Validation | 2025-12-16 | after this plan is committed |
| Test | 2025-12-17 and 12-18 | after `CHOICES.md` is committed; run **once** |

**Tickers:** 9, chosen by `scripts/pick_tickers.py` on the dev day only (`config/m5_tickers.csv`). It takes the 3 most liquid names, by executed notional, in each spread tier (one share class per issuer):
- large-tick: SPY, NVDA, IWM
- mid-tick: QQQ, GOOGL, AAPL
- small-tick: TSLA, META, AVGO

Each day is filtered to these symbols by `scripts/filter_day.sh`, which first checks that every symbol's book on the filtered file is identical to its book on the full day.

**Session window:** 09:45:00 to 15:45:00 Eastern on every day. This excludes the opening and closing auctions and their run-up. ITCH timestamps are ns since midnight Eastern. None of the research days is a half day.

**Quote:** the Nasdaq displayed best bid and ask and their sizes (TotalView, from the M2 order book). This is not the NBBO, and hidden liquidity is invisible. A quote is **valid** when both sides are present and ask > bid. Mid = (bid + ask)/2. The tick is $0.01 for all 9 names.

**Clock grid:** whole seconds t in the window. The state at t is the book after every message with timestamp ≤ t.

## 2. Order-flow imbalance (Cont, Kukanov and Stoikov, 2014)

For each message n that changes a symbol's best bid or ask (price or size), with (Pᴮ, qᴮ, Pᴬ, qᴬ) before (n−1) and after (n) the message:

e_n = 1{Pᴮ_n ≥ Pᴮ_{n−1}}·qᴮ_n − 1{Pᴮ_n ≤ Pᴮ_{n−1}}·qᴮ_{n−1} − 1{Pᴬ_n ≤ Pᴬ_{n−1}}·qᴬ_n + 1{Pᴬ_n ≥ Pᴬ_{n−1}}·qᴬ_{n−1}

- e_n = 0, counted and reported, when the quote before or after the message isn't valid.
- OFI over an interval (a, b] = Σ e_n over messages with timestamps in (a, b].
- **Normalised OFI** = OFI / D, where D is the ticker's time-weighted mean of (qᴮ + qᴬ)/2 over the train-day windows. The same D is used on every day.
- Mid change ΔP is in ticks.

## 3. Step 5.2: contemporaneous relationship (sanity check, train days only)

For Δ ∈ {1 s, 10 s, 60 s}, over non-overlapping grid intervals k in the window, one OLS per ticker-day:

ΔP_k = α + β·OFI_k + ε_k

**Reported:** β, its t-statistic (HAC, Newey–West with 5 lags), R² for each ticker-day, and the median R² per ticker and per tier across the 5 days.

**Gate before step 5.3:** at Δ = 10 s, β > 0 in all 45 ticker-days, and the median over tickers of each ticker's median R² is ≥ 0.10. If the gate fails, stop: look for a bug upstream (book, quote, OFI), report what was found, and only then continue. This is a pipeline check, not a hypothesis; CKS report R² around 0.65 on 2010 data.

## 4. Step 5.3: predictive test

**Sample:** every grid point t in the window with t + h also in the window, per ticker.
- Target: y_t = ΔP over (t, t+h], in ticks.
- Feature: x_t = normalised OFI over (t − w, t].

**Horizons:** h ∈ {1 s, 10 s, 60 s}. **The primary horizon is h = 10 s.**

**Model:** per ticker and horizon, OLS y = a + b·x. Steps:
1. Fit on the train days.
2. On the validation day, choose the lookback w ∈ {1, 5, 10, 30, 60} s, one value per horizon, common to all tickers, by the highest pooled validation out-of-sample R². Record it in `CHOICES.md`.
3. Refit on train + validation with that w.
4. Apply the frozen model to the test days.

**Metrics on the test days:**
- **Out-of-sample R²** = 1 − Σ(y − ŷ)² / Σ(y − ȳ_fit)², where ȳ_fit is the target mean in the fitting sample (the Campbell–Thompson form). It's reported per ticker and pooled over the 9 tickers: pooled sums of squares, each ticker with its own model.
- **IC:** Spearman rank correlation of ŷ and y, per ticker and pooled.
- **Hit rate:** among points with y ≠ 0 and ŷ ≠ 0, the share where sign(ŷ) = sign(y).

**Confidence intervals:**
- Moving-block bootstrap over time. Blocks are 300 consecutive grid points (5 minutes) within a day, resampled with replacement within each test day.
- The same block draw is used for all tickers, which keeps their cross-sectional dependence.
- B = 2,000 resamples, 95% percentile intervals, seed 1.
- ȳ_fit and the fitted model stay fixed under resampling.
- As a sensitivity check, the primary interval is also reported with 15-minute blocks.

**Decision rule (primary):** OFI has out-of-sample predictive power if, at h = 10 s, the 95% CI lower bound of the pooled test out-of-sample R² is > 0.

Other horizons, per-ticker and per-tier results are reported with their CIs as **secondary and exploratory**, without any correction for multiple comparisons. They don't change the primary conclusion.

## 5. Step 5.4: trading it through the M4 simulator, net of costs

**Signal:** ŷ_t from the frozen h = 10 s model, at every grid point, per ticker.

**Primary strategy (aggressive):**
- **Entry:** when flat with nothing open, and |ŷ_t| > θ·c, buy (ŷ > 0) or sell 100 shares with an IOC limited to 5 bps through the far touch.
  - c is the expected round-trip cost in ticks: the ticker's time-weighted mean spread over the train days, plus 2 × the take fee in ticks (2 × $0.0030 / $0.01 = 0.6 ticks).
- **Exit:** 10 s after entry, with the same kind of IOC. If any part of the exit doesn't fill, it's retried every 100 ms, up to 10 times. Anything still open after that is marked at the mid and reported separately.
- **Limits:** one position per ticker at a time; at most 100 shares per ticker. Every order goes through the M4c OMS and its risk checks.
- **θ** ∈ {0.5, 1, 1.5, 2} is chosen on the validation day by the highest net P&L, and recorded in `CHOICES.md` even if every option loses money.

**Secondary strategy (passive exit):** entry as above. The exit first rests at the near touch for 10 s, then crosses as above. This is the variant whose results depend on the fill model.

**Costs:**
- **Spread:** crossing it comes from the simulated fills themselves.
- **Fees,** from Nasdaq's price list for shares executed at or above $1 (https://www.nasdaqtrader.com/Trader.aspx?id=PriceListTrading2, fetched 2026-12-01; the page shows no effective date):
  - removing liquidity: $0.0030 per share ("Fees to Remove Liquidity … All MPIDs")
  - adding displayed liquidity: a credit of $0.0018 per share for Tape A and B securities and $0.0013 for Tape C ("Rebate to Add Displayed Liquidity … All other firms"), i.e. the base rate with no volume tier
  - Tape C = Nasdaq-listed (NVDA, QQQ, GOOGL, AAPL, TSLA, META, AVGO); Tape B = SPY, IWM
- No SEC or FINRA fees, and no borrow cost for shorts. Both are stated as limitations.

**Runs:** both strategies under all three fill models (queue, trade-through, touch) and at 0 and 1 ms latency each way.

**Metrics:**
- number of trades
- gross and net P&L in dollars
- net P&L per trade, in dollars and in bps of entry notional
- the share of exits that needed retries or were marked at the mid
- a Sharpe ratio from 5-minute net P&L buckets, labelled **intraday and not annualised** (two test days can't support an annual figure)

CIs come from the same 5-minute block bootstrap, with trades assigned to blocks by entry time.

**Decision rule:** the strategy makes money after costs only if, for the primary strategy under the queue model at 1 ms latency, the 95% CI of mean net P&L per trade on the test days lies entirely above 0. **Expected outcome: small or negative.** It will be reported as measured either way.

## 6. Process rules

1. **Order of loading:**
   - The validation day is downloaded only after this file is committed.
   - The test days are downloaded only after `CHOICES.md` (w per horizon, θ) is committed.
   - Steps 5.3 and 5.4 run on the test days **once**, with code frozen at a commit named in the results.
2. **Reruns:** if a bug forces a test-day rerun, both results are kept in RESULTS_LOG.md with the reason, and the fix is described.
3. **Generated figures:** every reported number and figure is produced by a committed script from saved files. Per-ticker-day intermediate files (the grid and OFI) are saved under `data/derived/` and summarised under `results/`.
4. **Changes:** any change to this plan after its commit is added below with its date and reason, before the affected data is loaded.

## 7. Known limitations (stated in advance)

- Nasdaq-only displayed quotes, not the NBBO; hidden liquidity is invisible.
- The simulator has no market impact: our orders never move the replayed market.
- 5 train days, 1 validation day, 2 test days: a small sample from one month.
- 9 liquid names chosen on one half day.
- The fee schedule is the base rate today, applied to December 2025 data.

## Deviations

**2026-12-02, found in the audit after the single test run (no reported result changes; the test results in RESULTS_LOG R-066 and R-067 stand as run):**

1. **Spread in the cost c (section 5).** The code took the train-day mean spread as the average of the quoted spread at each grid second, which approximates the time-weighted mean rather than computing it exactly. The exact time-weighted means, measured afterwards with `ofi_grid --spread`, put c within 0.42% of the values used (largest gap QQQ, −0.0084 ticks). With the exact c the signal sets are identical at every θ on the validation day and on both test days (`results/raw/m5-audit/spread/impact.txt`), so neither the θ choice nor any trade changes.
2. **Hold time (section 5).** The plan says the exit comes 10 s after entry. The code starts the 10 s timer at the decision time, so at 1 ms latency the exit is sent 10 s − 1 ms after the entry reaches the exchange. Rerunning the primary configuration with the timer at 10 s + 1 ms gives the same 4 trades and the same net P&L to the cent (`results/raw/m5-audit/hold/`).

Both checks reran the test days only to confirm that these details don't change the reported numbers. Nothing was chosen from them.

