# M5 choices made on the validation day (2025-12-16)

Made by the rules in `EVAL_PLAN.md`, using the train days (2025-12-08 to 12-12) and the validation day only. The test days (2025-12-17, 12-18) had not been downloaded when each entry below was committed.

## Step 5.3: lookback w per horizon

Rule (EVAL_PLAN §4): fit on train, choose the w ∈ {1, 5, 10, 30, 60} s with the highest pooled validation out-of-sample R², one w per horizon, common to all tickers.

w_by_h: 1=1, 10=1, 60=1

Pooled validation OOS R² of the chosen w: h = 1 s 0.0004; h = 10 s −0.0000; h = 60 s 0.0000. Every candidate is within ±0.0006 of 0, so on the validation day lagged OFI shows no meaningful out-of-sample predictive power at any horizon or lookback. The choice follows the rule anyway; the test days decide the primary question once. Full table: `results/raw/m5-predict/predictive_choose.txt`.

## Step 5.4: entry threshold θ

Pending: to be chosen on the validation day by the highest net P&L (EVAL_PLAN §5) once the strategy code is built and tested. The test days are downloaded only after θ is recorded here.
