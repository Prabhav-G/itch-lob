# M5 choices made on the validation day (2025-12-16)

Made by the rules in `EVAL_PLAN.md`, using the train days (2025-12-08 to 12-12) and the validation day only. The test days (2025-12-17, 12-18) had not been downloaded when each entry below was committed.

## Step 5.3: lookback w per horizon

Rule (EVAL_PLAN §4): fit on train, choose the w ∈ {1, 5, 10, 30, 60} s with the highest pooled validation out-of-sample R², one w per horizon, common to all tickers.

w_by_h: 1=1, 10=1, 60=1

Pooled validation OOS R² of the chosen w: h = 1 s 0.0004; h = 10 s −0.0000; h = 60 s 0.0000. Every candidate is within ±0.0006 of 0, so on the validation day lagged OFI shows no meaningful out-of-sample predictive power at any horizon or lookback. The choice follows the rule anyway; the test days decide the primary question once. Full table: `results/raw/m5-predict/predictive_choose.txt`.

## Step 5.4: entry threshold θ

Rule (EVAL_PLAN §5): the θ ∈ {0.5, 1, 1.5, 2} with the highest net P&L on the validation day, recorded even if every option loses money. Interpretation, fixed in code (`lobref.ofi_strategy.choose_theta`) before the validation runs: the net P&L is the primary strategy's (aggressive entry and exit) under the queue fill model at 1 ms latency each way, the configuration of the decision rule; ties go to the smaller θ (none occurred).

Model for the validation runs: h = 10 s, w = 1 s, fitted on the 5 train days; D and c from the train days.

theta: 2

| θ | trades | gross | fees | net | net per trade [95% CI] |
|---|---|---|---|---|---|
| 0.5 | 47 | −$450.00 | −$28.10 | −$478.10 | −$10.17 [−16.91, −1.96] |
| 1 | 19 | −$215.48 | −$11.40 | −$226.88 | −$11.94 [−24.55, 6.24] |
| 1.5 | 10 | −$221.68 | −$6.00 | −$227.68 | −$22.77 [−28.12, −17.34] |
| 2 | 3 | −$72.16 | −$1.80 | **−$73.96** | −$24.65 [−27.64, −18.80] |

Every θ loses money; θ = 2 loses least because it trades least (3 trades). With so few validation trades the choice is close to arbitrary, and the test days may produce very few or no trades at θ = 2. That is reported as measured. Runs: `results/raw/m5-strategy/val/` (signals, trades, OMS audit logs, P&L; every trade matches its audit log and every decision quote matches the grid).
