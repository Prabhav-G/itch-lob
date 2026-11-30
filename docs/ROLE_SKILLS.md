# Target roles and the skills this project covers

Researched 2026-11-29 from public job postings, careers pages and execution-algorithm references. Coverage is uneven:
- Several postings couldn't be read (blocked or closed), listed below.
- **Intern** postings mostly list languages and CS fundamentals.
- **Experienced** algo-dev postings and interview reports name the domain skills.

Both kinds were used. Treat the table as a summary of common patterns, not a standard.

## Roles

| | Quant research | Quant dev | Algo dev / execution dev |
|---|---|---|---|
| Core question | what to trade, and is the edge real | what infrastructure makes research and trading fast and correct | how to trade it: timing, price, size |
| Typical work | signals, statistics, backtests | market data, order books, simulators, research platforms, low-latency systems | execution algorithms, order management, routing, pre-trade risk, market-making logic |

## Recurring requirements → where the project covers them

| Requirement (seen in) | Project component |
|---|---|
| C++ and Python; data structures and algorithms (most intern postings: HRT, Optiver, IMC, Jump) | C++20 parser and book, Python research and verification |
| Performance and low latency (Liquidnet, AlgoQuant, Optiver) | M1/M2 benchmarks with p50/p99/p99.9; M4 matching-engine and tick-to-order latency |
| Order book data structures. An interview report describes Optiver live-coding a single-symbol order book. | M2: four book designs compared on a real day |
| Order management and order lifecycle (Liquidnet, AlgoQuant) | M4c order state machine with tested transitions |
| Execution algorithms, benchmark tracking (Liquidnet; execution references) | M4d TWAP, POV, passive-then-aggressive, VWAP |
| Transaction cost analysis: implementation shortfall, slippage, fill rates | M4e TCA from the audit log, bootstrap CIs, paired algorithm comparisons (R-054) |
| Simulation and back-testing of strategies (Liquidnet; the HRT algo developer FAQ mentions backtesting) | M4b event-driven simulator with queue-position and latency models |
| Market microstructure, order types (Liquidnet) | M2 analysis (halts, pauses, crossed books, replace semantics); M4a order types |
| Risk and compliance controls in execution flows; audit trails (AlgoQuant; execution references) | M4c pre-trade risk checks and the audit log |
| Event-driven programming (Liquidnet) | M4b event loop |
| Test automation (Liquidnet) | GoogleTest/pytest suites, property tests, CI on two operating systems |
| Concurrency and threading models (AlgoQuant, Jump) | M4 stretch: lock-free SPSC market-data queue |
| FIX and other market protocols (AlgoQuant, execution-role search results) | ITCH 5.0 (done); M4 stretch: minimal FIX 4.2 messages |
| Statistics and out-of-sample research (HRT algo developer, Citadel Securities research roles) | M5 pre-registered OFI study |

**Not covered (stated as limitations):** smart order routing across venues, since the data is Nasdaq only, and FX- or crypto-specific connectivity.

## Sources
- [HRT student opportunities](https://www.hudsonrivertrading.com/student-opportunities), including the Algorithm Developer FAQ on researching, backtesting and monitoring strategies.
- [Liquidnet: Algorithmic Trading Developer](https://wellfound.com/jobs/4767112-algorithmic-trading-developer) lists benchmark-tracking and liquidity-seeking algorithms, microstructure, order types, simulation and back-testing, order management, test automation and event-driven design.
- [AlgoQuant: Senior Developer, Execution Technology](https://builtin.com/job/senior-developer-execution-technology/7366464) lists execution and order management systems, order lifecycles, concurrency, resilience and risk/compliance controls. The posting has since been removed.
- [Optiver: Software Engineer Internship (2027)](https://www.optiver.com/join-us/jobs/technology/london/software-engineer-internship-2027-start/)
- [IMC: Software Engineer Intern, Summer 2027](https://www.imc.com/us/careers/jobs/4823924101)
- [Jump Trading: Campus Software Engineer Intern](https://simplify.jobs/p/5eb655ae-5b71-490f-93e4-7026519c395f/Campus-Software-Engineer-Intern)
- [Citadel Securities: Quantitative Research Engineer intern](https://www.citadelsecurities.com/careers/details/quantitative-research-engineer-phd-intern-us/)
- [Optiver interview guide](https://interviewlegend.com/guides/optiver) is a third-party report of order-book live coding.
- [CoinRoutes: TWAP, VWAP, POV and IS explained](https://coinroutes.com/academy/crypto-execution-algorithms-twap-vwap-pov-is/)
- [Kearns: Implementation Shortfall](https://www.cis.upenn.edu/~mkearns/finread/impshort.pdf)
- Couldn't be read (blocked, rate-limited or removed): the HRT 2027 algorithm development posting on The Muse and eFinancialCareers, Selby Jennings "Execution Algo Developer – C++", the AlgoQuant Greenhouse posting, and the SIG Trading System Engineering internship (Harvard listing).
