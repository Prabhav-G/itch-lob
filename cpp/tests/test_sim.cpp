// Execution simulator tests: queue position, fill models, crossing adds and
// replaces, aggressive orders and liquidity consumption, latency, cancels,
// determinism, and "no shadow orders => replay identical to the plain book".
#include <gtest/gtest.h>

#include <cstdio>

#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "itch_builder.hpp"
#include "lob/book/top_digest.hpp"
#include "lob/sim/sim.hpp"

using namespace lob::sim;

namespace {

constexpr uint16_t kLoc = 5;

Msg add(uint64_t ts, uint64_t ref, char side, uint32_t sh, uint32_t px) {
  return Msg('A', 36).hdr(kLoc, 0, ts).be(11, 8, ref).str(19, std::string(1, side)).be(20, 4, sh)
      .str(24, "SIM     ").be(32, 4, px);
}
Msg exec(uint64_t ts, uint64_t ref, uint32_t sh) {
  return Msg('E', 31).hdr(kLoc, 0, ts).be(11, 8, ref).be(19, 4, sh).be(23, 8, 1);
}
Msg cxl(uint64_t ts, uint64_t ref, uint32_t sh) {
  return Msg('X', 23).hdr(kLoc, 0, ts).be(11, 8, ref).be(19, 4, sh);
}
Msg del(uint64_t ts, uint64_t ref) { return Msg('D', 19).hdr(kLoc, 0, ts).be(11, 8, ref); }
Msg exec_px(uint64_t ts, uint64_t ref, uint32_t sh, uint32_t px) {
  return Msg('C', 36).hdr(kLoc, 0, ts).be(11, 8, ref).be(19, 4, sh).be(23, 8, 1).str(31, "Y").be(32, 4, px);
}
// Stock Trading Action: 'T' trading, 'H' halted.
Msg state(uint64_t ts, char st) {
  return Msg('H', 25).hdr(kLoc, 0, ts).str(11, "SIM     ").str(19, std::string(1, st)).str(21, "    ");
}
Msg repl(uint64_t ts, uint64_t old_ref, uint64_t new_ref, uint32_t sh, uint32_t px) {
  return Msg('U', 35).hdr(kLoc, 0, ts).be(11, 8, old_ref).be(19, 8, new_ref).be(27, 4, sh).be(31, 4, px);
}

// Executes scripted actions at given times (via timers) and records reports.
struct Script : Strategy {
  struct Act { uint64_t at; bool cancel; Side side; uint32_t px, qty; Tif tif; size_t target; };
  std::vector<Act> acts;
  std::vector<uint64_t> ids;  // shadow id of each send, in order
  std::vector<SimReport> reps;
  void on_start(Simulator& s) override { for (size_t i = 0; i < acts.size(); ++i) s.timer(acts[i].at, i); }
  void on_timer(Simulator& s, uint64_t i) override {
    const Act& a = acts[i];
    if (a.cancel) s.cancel(ids.at(a.target));
    else ids.push_back(s.send(kLoc, a.side, a.px, a.qty, a.tif));
  }
  void on_report(Simulator&, const SimReport& r) override { reps.push_back(r); }
  std::vector<SimReport> fills() const {
    std::vector<SimReport> f;
    for (auto& r : reps) if (r.type == RType::kFill) f.push_back(r);
    return f;
  }
  uint32_t filled() const { uint32_t q = 0; for (auto& r : fills()) q += r.qty; return q; }
};

// Real days send a trading-state message for every symbol before the open;
// test streams get one at t=0 (unless the test controls states itself).
std::unique_ptr<Simulator> run(const std::vector<uint8_t>& body, Script& s, Config cfg = {},
                               bool open = true) {
  std::vector<uint8_t> buf;
  if (open) { auto h = state(0, 'T'); buf.insert(buf.end(), h.b.begin(), h.b.end()); }
  buf.insert(buf.end(), body.begin(), body.end());
  auto sim = std::make_unique<Simulator>(cfg, &s);
  sim->start();
  auto r = lob::itch::parse(buf.data(), buf.size(), *sim);
  EXPECT_EQ(r.status, lob::itch::ParseStatus::kOk);
  sim->finish();
  return sim;
}

Script::Act buy(uint64_t at, uint32_t px, uint32_t q, Tif t = Tif::kDay) { return {at, false, Side::kBid, px, q, t, 0}; }
Script::Act sell(uint64_t at, uint32_t px, uint32_t q, Tif t = Tif::kDay) { return {at, false, Side::kAsk, px, q, t, 0}; }
Script::Act cancel(uint64_t at, size_t target) { return {at, true, Side::kBid, 0, 0, Tif::kDay, target}; }

}  // namespace

TEST(Sim, QueuePositionIsTrackedExactly) {
  // Real bids at 100: r1 100 shares, r2 50. We join at t=15 behind 150 shares.
  auto buf = cat({add(10, 1, 'B', 100, 100), add(11, 2, 'B', 50, 100),
                  add(20, 3, 'B', 40, 100),   // r3 arrives after us: behind
                  exec(30, 1, 60),            // ahead 150 -> 90, no fill
                  cxl(31, 2, 50),             // r2 fully cancelled: ahead 40
                  exec(32, 1, 40),            // r1 gone: ahead 0
                  exec(33, 3, 5),             // r3 behind us traded: we'd have been hit first
                  exec(34, 3, 30)});          // fills our last 5 (budget 30, we need 5)
  Script s;
  s.acts = {buy(15, 100, 10)};
  auto sim = run(buf, s);
  auto f = s.fills();
  ASSERT_EQ(f.size(), 2u);
  EXPECT_EQ(f[0].qty, 5u); EXPECT_EQ(f[0].exch_time, 33u); EXPECT_EQ(f[0].kind, FillKind::kQueue);
  EXPECT_EQ(f[1].qty, 5u); EXPECT_EQ(f[1].leaves, 0u); EXPECT_EQ(f[1].price, 100u);
  EXPECT_EQ(sim->stats().behind_exec_while_ahead, 0u);
}

TEST(Sim, NoFillWhileOrdersAheadAreStillThere) {
  auto buf = cat({add(10, 1, 'B', 100, 100), exec(30, 1, 60), exec(31, 1, 30)});  // r1 never empties
  Script s;
  s.acts = {buy(15, 100, 10)};
  run(buf, s);
  EXPECT_EQ(s.filled(), 0u);
}

TEST(Sim, ReplaceOfAnOrderAheadMovesItBehind) {
  auto buf = cat({add(10, 1, 'B', 100, 100),
                  repl(20, 1, 11, 100, 100),  // r1 replaced: loses priority, now behind us
                  exec(30, 11, 7)});          // executes the replaced order: we'd go first
  Script s;
  s.acts = {buy(15, 100, 10)};
  run(buf, s);
  EXPECT_EQ(s.filled(), 7u);
}

TEST(Sim, TradeThroughFillsInEveryModel) {
  // We bid 101 above the real best bid 100; a sell aggressor hits 100.
  auto buf = cat({add(10, 1, 'B', 50, 100), exec(30, 1, 20)});
  for (FillModel m : {FillModel::kQueue, FillModel::kTradeThrough, FillModel::kTouch}) {
    Script s;
    s.acts = {buy(15, 101, 10)};
    run(buf, s, Config{0, 0, m});
    EXPECT_EQ(s.filled(), 10u) << static_cast<int>(m);
  }
}

TEST(Sim, FillModelsDifferAtOurPrice) {
  // Same price, orders ahead of us: only kTouch fills (ignores the queue).
  auto buf = cat({add(10, 1, 'B', 100, 100), exec(30, 1, 40)});
  Script q, tt, touch;
  q.acts = tt.acts = touch.acts = {buy(15, 100, 10)};
  run(buf, q, Config{0, 0, FillModel::kQueue});
  run(buf, tt, Config{0, 0, FillModel::kTradeThrough});
  run(buf, touch, Config{0, 0, FillModel::kTouch});
  EXPECT_EQ(q.filled(), 0u);
  EXPECT_EQ(tt.filled(), 0u);
  EXPECT_EQ(touch.filled(), 10u);
}

TEST(Sim, CrossingAddAndReplaceTradeWithUs) {
  // We rest a bid at 100 on an empty book; a real ask is added AT 100 (touch)
  // and later one BELOW it (strict cross). Then a real ask is replaced into a
  // crossing price.
  auto buf = cat({add(20, 1, 'S', 4, 100), add(30, 2, 'S', 3, 99),
                  add(40, 3, 'S', 9, 105), repl(50, 3, 33, 9, 98)});
  Script q, tt;
  q.acts = tt.acts = {buy(10, 100, 10)};
  run(buf, q, Config{0, 0, FillModel::kQueue});
  run(buf, tt, Config{0, 0, FillModel::kTradeThrough});
  // queue: 4 (touch add) + 3 (strict add) + 3 (replace into 98) = 10
  EXPECT_EQ(q.filled(), 10u);
  for (auto& f : q.fills()) EXPECT_EQ(f.kind, FillKind::kCrossingAdd);
  // trade-through: only strict crosses: 3 + 7
  EXPECT_EQ(tt.filled(), 10u);
  EXPECT_EQ(tt.fills().size(), 2u);
}

TEST(Sim, AggressiveOrdersTakeLiquidityOnceAndIocCancelsRest) {
  auto buf = cat({add(10, 1, 'S', 20, 101), add(11, 2, 'S', 30, 101), add(12, 3, 'S', 50, 102)});
  Script s;
  s.acts = {buy(20, 102, 60, Tif::kIOC), buy(21, 102, 60, Tif::kIOC)};
  run(buf, s);
  auto f = s.fills();
  // first order: 20@101 + 30@101 + 10@102; second: only 40 left @102, rest cancelled
  ASSERT_EQ(f.size(), 4u);
  EXPECT_EQ(f[0].price, 101u); EXPECT_EQ(f[0].qty, 20u);
  EXPECT_EQ(f[1].qty, 30u);
  EXPECT_EQ(f[2].price, 102u); EXPECT_EQ(f[2].qty, 10u);
  EXPECT_EQ(f[3].qty, 40u); EXPECT_EQ(f[3].kind, FillKind::kAggressive);
  EXPECT_EQ(s.reps.back().type, RType::kCancelled);
  EXPECT_EQ(s.reps.back().qty, 20u);
}

// Randomized: real orders are only added or partly cancelled (never executed
// or deleted), and our IOC orders repeatedly sweep the book. Each real order
// can be taken at most once up to its size, so per price level our
// aggressive fills can never exceed the shares ever added there. A simulator
// that forgot what it already took would exceed this.
TEST(Sim, RepeatedSweepsNeverTakeTheSameSharesTwice) {
  int sweeps_that_filled = 0;
  for (uint64_t seed = 1; seed <= 30; ++seed) {
    std::mt19937_64 rng(seed);
    std::vector<uint8_t> body;
    std::map<std::pair<char, uint32_t>, uint64_t> added;
    std::vector<std::pair<uint64_t, uint32_t>> live;  // (ref, shares)
    Script s;
    uint64_t ts = 2, ref = 1;
    for (int i = 0; i < 300; ++i) {
      if (live.empty() || rng() % 4 != 0) {
        const bool bid = rng() % 2;
        const uint32_t px = bid ? 96 + static_cast<uint32_t>(rng() % 4) : 101 + static_cast<uint32_t>(rng() % 4);
        const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 40);
        const Msg m = add(ts, ref, bid ? 'B' : 'S', sh, px);
        body.insert(body.end(), m.b.begin(), m.b.end());
        added[{bid ? 'B' : 'S', px}] += sh;
        live.push_back({ref++, sh});
      } else {
        auto& [r, sh] = live[rng() % live.size()];
        if (sh > 1) {
          const uint32_t q = 1 + static_cast<uint32_t>(rng() % (sh - 1));
          const Msg m = cxl(ts, r, q);
          body.insert(body.end(), m.b.begin(), m.b.end());
          sh -= q;
        }
      }
      if (rng() % 3 == 0) {  // a sweep right after this message
        const bool buy_side = rng() % 2;
        const uint32_t px = buy_side ? 101 + static_cast<uint32_t>(rng() % 4) : 96 + static_cast<uint32_t>(rng() % 4);
        s.acts.push_back({ts + 1, false, buy_side ? Side::kBid : Side::kAsk, px, 1 + static_cast<uint32_t>(rng() % 80),
                          Tif::kIOC, 0});
      }
      ts += 2;
    }
    run(body, s);
    std::map<std::pair<char, uint32_t>, uint64_t> taken;
    std::map<uint64_t, bool> filled_any;
    for (const auto& r : s.fills()) {
      ASSERT_EQ(r.kind, FillKind::kAggressive);
      taken[{r.side == Side::kBid ? 'S' : 'B', r.price}] += r.qty;
      filled_any[r.id] = true;
    }
    for (const auto& [key, q] : taken)
      ASSERT_LE(q, added[key]) << "seed " << seed << ": took more than ever displayed at " << key.first << key.second;
    sweeps_that_filled += static_cast<int>(filled_any.size());
  }
  EXPECT_GT(sweeps_that_filled, 300) << "the sweeps should actually trade";
}

// Market volume and notional, for interval VWAP: E at the resting order's
// price, C at its execution price, P (hidden) at its price, Q (cross) excluded.
TEST(Sim, TradedVolumeAndNotionalByExecutionType) {
  const Msg trade = Msg('P', 44).hdr(kLoc, 0, 40).be(11, 8, 0).str(19, "B").be(20, 4, 30).str(24, "SIM     ")
                        .be(32, 4, 105).be(36, 8, 7);
  const Msg cross = Msg('Q', 40).hdr(kLoc, 0, 50).be(11, 8, 1000).str(19, "SIM     ").be(27, 4, 104)
                        .be(31, 8, 8).str(39, "O");
  auto buf = cat({add(10, 1, 'S', 100, 101), exec(20, 1, 10), exec_px(30, 1, 20, 103), trade, cross});
  Script s;
  auto sim = run(buf, s);
  EXPECT_EQ(sim->traded_volume(kLoc), 10u + 20u + 30u);
  EXPECT_EQ(sim->traded_notional(kLoc), 10u * 101 + 20u * 103 + 30u * 105);
}

// Every fill carries the real book's quote when it happened, taken before the
// message that caused it is applied (the TCA's benchmark for spread paid).
TEST(Sim, FillsCarryThePreTradeQuote) {
  auto buf = cat({add(10, 1, 'B', 10, 100), add(11, 2, 'S', 50, 104), add(12, 3, 'S', 30, 105),
                  exec(30, 1, 10),             // r1 was ahead of us: no fill
                  add(31, 4, 'B', 20, 100),    // behind us
                  exec(32, 4, 20),             // hits us first; empties the bid side
                  add(50, 5, 'B', 5, 90)});
  Script s;
  s.acts = {buy(15, 100, 10), buy(20, 105, 60, Tif::kIOC), buy(40, 105, 5, Tif::kIOC)};
  run(buf, s, Config{0, 7, FillModel::kQueue});
  auto f = s.fills();
  ASSERT_EQ(f.size(), 4u);
  // t=20 aggressive: 50 @ 104 and 10 @ 105 against bid 100 / ask 104
  EXPECT_EQ(f[0].kind, FillKind::kAggressive); EXPECT_EQ(f[0].price, 104u);
  EXPECT_EQ(f[1].kind, FillKind::kAggressive); EXPECT_EQ(f[1].price, 105u);
  for (int k : {0, 1}) { EXPECT_EQ(f[k].quote_bid, 100u); EXPECT_EQ(f[k].quote_ask, 104u); }
  // t=32 passive: quoted before the execution removed the last bid
  EXPECT_EQ(f[2].kind, FillKind::kQueue); EXPECT_EQ(f[2].exch_time, 32u); EXPECT_EQ(f[2].time, 39u);
  EXPECT_EQ(f[2].quote_bid, 100u); EXPECT_EQ(f[2].quote_ask, 104u);
  // t=40 aggressive with no bids: one-sided quote (the real ask is still 104)
  EXPECT_EQ(f[3].price, 105u); EXPECT_EQ(f[3].quote_bid, 0u); EXPECT_EQ(f[3].quote_ask, 104u);
}

// The touch a strategy can actually trade at excludes shares it already took.
TEST(Sim, AvailableTouchExcludesSharesWeTook) {
  auto buf = cat({add(10, 1, 'S', 30, 101), add(11, 2, 'S', 50, 102)});
  Script s;
  s.acts = {buy(20, 101, 20, Tif::kIOC)};
  auto sim = run(buf, s);
  auto a = sim->available(kLoc, Side::kAsk);
  EXPECT_EQ(a.price, 101u);
  EXPECT_EQ(a.shares, 10u);
  Script s2;
  s2.acts = {buy(20, 101, 30, Tif::kIOC)};
  auto sim2 = run(buf, s2);
  a = sim2->available(kLoc, Side::kAsk);
  EXPECT_EQ(a.price, 102u) << "the top level is used up by us";
  EXPECT_EQ(a.shares, 50u);
  EXPECT_EQ(sim2->available(kLoc, Side::kBid).price, 0u) << "empty side";
}

TEST(Sim, LatencyDelaysArrivalAndReports) {
  // Liquidity at 101 exists only between t=10 and t=100.
  auto buf = cat({add(10, 1, 'S', 50, 101), del(100, 1), add(200, 2, 'B', 1, 90)});
  Script fast, slow;
  fast.acts = slow.acts = {buy(50, 101, 10, Tif::kIOC)};
  run(buf, fast, Config{20, 5, FillModel::kQueue});   // arrives at 70: liquidity there
  run(buf, slow, Config{80, 5, FillModel::kQueue});   // arrives at 130: gone
  EXPECT_EQ(fast.filled(), 10u);
  EXPECT_EQ(fast.fills()[0].exch_time, 70u);
  EXPECT_EQ(fast.fills()[0].time, 75u);  // + market-data latency
  EXPECT_EQ(slow.filled(), 0u);
  EXPECT_EQ(slow.reps.back().type, RType::kCancelled);
}

TEST(Sim, CancelRemovesRestingOrderAndUnknownCancelRejects) {
  auto buf = cat({add(10, 1, 'B', 5, 100), add(100, 2, 'S', 50, 100)});  // ask at 100 would cross us
  Script s;
  s.acts = {buy(20, 100, 10), cancel(30, 0), cancel(40, 0)};  // second cancel: already gone
  run(buf, s);
  EXPECT_EQ(s.filled(), 0u);
  int cancelled = 0, rejected = 0;
  for (auto& r : s.reps) { cancelled += r.type == RType::kCancelled; rejected += r.type == RType::kRejected; }
  EXPECT_EQ(cancelled, 1);
  EXPECT_EQ(rejected, 1);
}

TEST(Sim, NoShadowOrdersReplayEqualsPlainBook) {
  // Random book stream: the simulator's internal book must hash exactly like
  // a plain book when no strategy orders are placed.
  std::mt19937_64 rng(9);
  std::vector<Msg> ms;
  std::vector<uint64_t> live;
  uint64_t ts = 1, next = 1;
  for (int i = 0; i < 5000; ++i) {
    ts += 1 + rng() % 5;
    if (live.empty() || rng() % 3) {
      ms.push_back(add(ts, next, rng() % 2 ? 'B' : 'S', 1 + rng() % 100, 90 + rng() % 20));
      live.push_back(next++);
    } else {
      const size_t k = rng() % live.size();
      ms.push_back(del(ts, live[k]));
      live[k] = live.back();
      live.pop_back();
    }
  }
  std::vector<uint8_t> buf;
  for (auto& m : ms) buf.insert(buf.end(), m.b.begin(), m.b.end());
  Script none;
  auto sim = run(buf, none);
  lob::book::TopDigest<lob::book::OpenVecBook> plain;
  lob::itch::parse(buf.data(), buf.size(), plain);
  EXPECT_EQ(sim->book_hash(), plain.hash);
}

TEST(Sim, Deterministic) {
  auto buf = cat({add(10, 1, 'B', 100, 100), add(11, 2, 'S', 100, 102), exec(30, 1, 60),
                  add(40, 3, 'S', 30, 100), exec(50, 2, 10)});
  auto once = [&]() {
    Script s;
    s.acts = {buy(15, 100, 10), sell(16, 101, 5), buy(35, 102, 3, Tif::kIOC), cancel(60, 0)};
    run(buf, s, Config{3, 2, FillModel::kQueue});
    std::vector<std::tuple<int, uint64_t, uint32_t, uint32_t, uint64_t>> v;
    for (auto& r : s.reps) v.emplace_back(static_cast<int>(r.type), r.id, r.price, r.qty, r.time);
    return v;
  };
  EXPECT_EQ(once(), once());
}

TEST(Sim, ExecutionsAtAnotherPriceNeverFillUs) {
  // 'C' = executed at a price different from the display price: not FIFO
  // evidence at our level. It must not fill us, but it does shrink the queue.
  auto buf = cat({add(10, 1, 'B', 100, 100), add(20, 2, 'B', 50, 100),
                  exec_px(30, 2, 50, 101),    // behind us, executed at 101: no fill
                  exec_px(31, 1, 100, 100),   // the order ahead leaves via C: queue now empty
                  exec(40, 3, 1)});           // unknown ref: ignored
  Script s;
  s.acts = {buy(15, 100, 10)};
  auto sim = run(buf, s);
  EXPECT_EQ(s.filled(), 0u);
  EXPECT_EQ(sim->stats().c_execs_ignored_for_fills, 2u);
}

TEST(Sim, CrossingAddNeedsAnEmptyQueueExceptUnderTouch) {
  // Real bid ahead of us at 100; a real ask is added at 100 and RESTS: the
  // book was locked, nothing traded, so we must not fill (queue, trade-through).
  auto buf = cat({add(10, 1, 'B', 100, 100), add(20, 2, 'S', 30, 100), add(21, 3, 'S', 30, 99)});
  Script q, tt, touch;
  q.acts = tt.acts = touch.acts = {buy(15, 100, 10)};
  auto sq = run(buf, q, Config{0, 0, FillModel::kQueue});
  run(buf, tt, Config{0, 0, FillModel::kTradeThrough});
  run(buf, touch, Config{0, 0, FillModel::kTouch});
  EXPECT_EQ(q.filled(), 0u);
  EXPECT_EQ(tt.filled(), 0u);
  EXPECT_EQ(touch.filled(), 10u);
  EXPECT_EQ(sq->stats().crossing_add_blocked_by_queue, 2u);
}

TEST(Sim, NoFillsWhileHalted) {
  auto buf = cat({state(1, 'T'), add(10, 1, 'S', 50, 101), add(11, 2, 'B', 50, 99),
                  state(20, 'H'),
                  add(30, 3, 'S', 5, 99),     // would cross our resting bid: halted, no fill
                  exec(31, 2, 10),            // trade-through: halted, no fill
                  state(50, 'T'),
                  add(60, 4, 'S', 4, 99)});   // trading again: crossing add fills 4
  Script s;
  s.acts = {buy(15, 100, 10), buy(25, 101, 7, Tif::kIOC)};  // IOC during halt: no taking
  auto sim = run(buf, s, Config{}, /*open=*/false);
  auto f = s.fills();
  ASSERT_EQ(f.size(), 1u);
  EXPECT_EQ(f[0].qty, 4u);
  EXPECT_EQ(f[0].exch_time, 60u);
  EXPECT_EQ(sim->stats().fills_blocked_halted, 2u);
  bool ioc_cancelled = false;
  for (auto& r : s.reps) if (r.type == RType::kCancelled && r.qty == 7) ioc_cancelled = true;
  EXPECT_TRUE(ioc_cancelled);
}

TEST(Sim, CancelAfterFullFillIsCountedAsTooLate) {
  auto buf = cat({add(10, 1, 'S', 50, 100)});
  Script s;
  s.acts = {buy(20, 100, 10, Tif::kDay), cancel(30, 0)};  // fully filled on arrival, then cancel
  auto sim = run(buf, s);
  EXPECT_EQ(s.filled(), 10u);
  EXPECT_EQ(sim->stats().cancel_too_late, 1u);
  EXPECT_EQ(sim->stats().rejects, 1u);
}

TEST(Sim, IncomingOrderThatWouldCrossOurOwnRestingOrderIsCancelled) {
  auto buf = cat({add(10, 1, 'S', 50, 102), add(11, 2, 'B', 50, 98), add(100, 3, 'B', 1, 90)});
  Script s;
  s.acts = {sell(20, 100, 10),                 // our resting ask at 100 (inside the spread)
            buy(30, 101, 5, Tif::kIOC),        // would cross our own ask: cancelled, no fill
            buy(40, 99, 5)};                   // doesn't cross: rests normally
  auto sim = run(buf, s);
  EXPECT_EQ(s.filled(), 0u);
  EXPECT_EQ(sim->stats().self_cross_cancelled, 1u);
  int cancelled5 = 0;
  for (auto& r : s.reps) cancelled5 += (r.type == RType::kCancelled && r.qty == 5);
  EXPECT_EQ(cancelled5, 1);
}

// ---------------------------------------------------------------------------
// Property test: random real order flow (with halts) + a random strategy, under
// every fill model and two latencies. Real messages have EVEN timestamps and
// all strategy activity happens at ODD times, so every fill can be traced to
// exactly one cause. The test keeps its own record of real orders (independent
// of the simulator) and checks conservation and causality for every fill.
namespace prop {

struct Real { Side side; uint32_t px; uint32_t sh; };
struct Meta { uint64_t ts; char type; Side side; uint32_t px; uint32_t sh; char state; uint32_t opx = 0, osh = 0; };  // opx/osh: replaced order (U)

struct Flow {
  std::vector<uint8_t> buf;
  std::vector<Meta> meta;  // one per message, in order; ts strictly increasing
  uint64_t end_ts = 0;
};

Flow make_flow(uint64_t seed, int n) {
  std::mt19937_64 rng(seed);
  Flow f;
  std::map<uint64_t, Real> live;
  uint64_t ts = 2, next = 1;
  char st = 'T';
  auto emit = [&](const Msg& m, Meta mt) {
    f.buf.insert(f.buf.end(), m.b.begin(), m.b.end());
    mt.ts = ts;
    mt.state = st;
    f.meta.push_back(mt);
    ts += 2 * (1 + rng() % 3);
  };
  emit(state(ts, 'T'), {0, 'H', Side::kBid, 0, 0, 'T'});
  for (int i = 0; i < n; ++i) {
    const int op = static_cast<int>(rng() % 100);
    auto pick = [&]() { auto it = live.begin(); std::advance(it, static_cast<long>(rng() % live.size())); return it; };
    if (op < 2) {  // halt / resume
      st = st == 'T' ? 'H' : 'T';
      emit(state(ts, st), {0, 'H', Side::kBid, 0, 0, st});
    } else if (op < 42 || live.empty()) {  // add, never crossing the real book
      const bool bid = rng() % 2;
      const uint32_t px = bid ? 95 + static_cast<uint32_t>(rng() % 5) : 101 + static_cast<uint32_t>(rng() % 5);
      const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 60);
      emit(add(ts, next, bid ? 'B' : 'S', sh, px), {0, 'A', bid ? Side::kBid : Side::kAsk, px, sh, 0});
      live[next++] = {bid ? Side::kBid : Side::kAsk, px, sh};
    } else if (op < 60) {  // E: partial or full execution
      auto it = pick();
      const uint32_t q = 1 + static_cast<uint32_t>(rng() % it->second.sh);
      emit(exec(ts, it->first, q), {0, 'E', it->second.side, it->second.px, q, 0});
      if ((it->second.sh -= q) == 0) live.erase(it);
    } else if (op < 65) {  // C: execution at another price
      auto it = pick();
      const uint32_t q = 1 + static_cast<uint32_t>(rng() % it->second.sh);
      emit(exec_px(ts, it->first, q, it->second.px + 1), {0, 'C', it->second.side, it->second.px, q, 0});
      if ((it->second.sh -= q) == 0) live.erase(it);
    } else if (op < 75) {  // X: partial or full cancel
      auto it = pick();
      const uint32_t q = 1 + static_cast<uint32_t>(rng() % it->second.sh);
      emit(cxl(ts, it->first, q), {0, 'X', it->second.side, it->second.px, q, 0});
      if ((it->second.sh -= q) == 0) live.erase(it);
    } else if (op < 85) {  // D
      auto it = pick();
      emit(del(ts, it->first), {0, 'D', it->second.side, it->second.px, it->second.sh, 0});
      live.erase(it);
    } else {  // U: replace to a new price/size on the same side
      auto it = pick();
      const bool bid = it->second.side == Side::kBid;
      const uint32_t px = bid ? 95 + static_cast<uint32_t>(rng() % 5) : 101 + static_cast<uint32_t>(rng() % 5);
      const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 60);
      emit(repl(ts, it->first, next, sh, px), {0, 'U', it->second.side, px, sh, 0, it->second.px, it->second.sh});
      live.erase(it);
      live[next++] = {bid ? Side::kBid : Side::kAsk, px, sh};
    }
  }
  f.end_ts = ts;
  return f;
}

// Random strategy: at odd times, sends limit orders (Day or IOC) at prices that
// can be passive, marketable or crossing, and cancels earlier orders.
struct RandomStrategy : Strategy {
  std::mt19937_64 rng;
  uint64_t end_ts;
  int actions;
  struct Sent { Side side; uint32_t px, qty; };
  std::map<uint64_t, Sent> sent;
  std::vector<SimReport> reps;
  RandomStrategy(uint64_t seed, uint64_t end, int n) : rng(seed), end_ts(end), actions(n) {}
  void on_start(Simulator& s) override {
    for (int i = 0; i < actions; ++i) s.timer(1 + 2 * (rng() % (end_ts / 2)), static_cast<uint64_t>(i));
  }
  void on_timer(Simulator& s, uint64_t) override {
    if (!sent.empty() && rng() % 4 == 0) {
      auto it = sent.begin();
      std::advance(it, static_cast<long>(rng() % sent.size()));
      s.cancel(it->first);
      return;
    }
    const Side side = rng() % 2 ? Side::kBid : Side::kAsk;
    const uint32_t px = 96 + static_cast<uint32_t>(rng() % 9);   // 96..104: passive, inside or crossing
    const uint32_t qty = 1 + static_cast<uint32_t>(rng() % 50);
    const Tif tif = rng() % 3 == 0 ? Tif::kIOC : Tif::kDay;
    sent[s.send(kLoc, side, px, qty, tif)] = {side, px, qty};
  }
  void on_report(Simulator&, const SimReport& r) override { reps.push_back(r); }
};

bool worse(Side ours, uint32_t trade_px, uint32_t our_px) {  // trade at a worse price than ours
  return ours == Side::kBid ? trade_px < our_px : trade_px > our_px;
}

}  // namespace prop

TEST(Sim, PropertyFillsAreConservedAndCausal) {
  using namespace prop;
  int checked_fills = 0, runs = 0, aggregate_checks = 0;
  for (uint64_t seed = 1; seed <= 25; ++seed) {
    const Flow f = make_flow(seed, 3000);
    for (FillModel model : {FillModel::kQueue, FillModel::kTradeThrough, FillModel::kTouch}) {
      for (uint64_t lat : {uint64_t{0}, uint64_t{4}}) {
        RandomStrategy strat(seed * 7 + lat, f.end_ts, 400);
        Simulator sim(Config{lat, 2, model}, &strat);
        sim.start();
        ASSERT_EQ(lob::itch::parse(f.buf.data(), f.buf.size(), sim).status, lob::itch::ParseStatus::kOk);
        sim.finish();
        ++runs;

        // Index fills by the exchange time that caused them.
        std::map<uint64_t, std::vector<SimReport>> fills_at;
        std::map<uint64_t, uint64_t> filled_by_order, cancelled_by_order;
        for (const auto& r : strat.reps) {
          if (r.type == RType::kFill) {
            fills_at[r.exch_time].push_back(r);
            filled_by_order[r.id] += r.qty;
            ++checked_fills;
          }
          if (r.type == RType::kCancelled) cancelled_by_order[r.id] += r.qty;
          ASSERT_EQ(r.time, r.exch_time + 2) << "market-data latency";
        }
        // Per order: never overfilled; terminated orders add up exactly.
        for (const auto& [id, o] : strat.sent) {
          ASSERT_LE(filled_by_order[id], o.qty) << "order " << id;
          if (cancelled_by_order.count(id)) ASSERT_EQ(filled_by_order[id] + cancelled_by_order[id], o.qty) << id;
        }
        // Walk the real messages independently, checking every fill's cause.
        size_t mi = 0;
        std::map<std::pair<Side, uint32_t>, uint64_t> book;  // test-side (side, px) -> shares
        for (const auto& [t, fs] : fills_at) {
          uint64_t sum = 0;
          for (const auto& r : fs) sum += r.qty;
          if (t % 2 == 0) {
            // Passive fill caused by the real message at time t.
            while (mi < f.meta.size() && f.meta[mi].ts < t) ++mi;
            ASSERT_LT(mi, f.meta.size());
            const Meta& m = f.meta[mi];
            ASSERT_EQ(m.ts, t) << "a passive fill has no real message at its time";
            ASSERT_EQ(m.state, 'T') << "fill while halted, t=" << t;
            for (const auto& r : fs) {
              const RandomStrategy::Sent& o = strat.sent.at(r.id);
              ASSERT_EQ(r.price, o.px) << "passive fills are at our limit price";
              if (m.type == 'E') {
                ASSERT_TRUE(r.kind == FillKind::kQueue || r.kind == FillKind::kTradeThrough);
                ASSERT_EQ(r.side, m.side) << "execution on the other side filled us";
                if (r.kind == FillKind::kQueue) ASSERT_EQ(o.px, m.px);
                else ASSERT_TRUE(worse(r.side, m.px, o.px)) << "trade-through fill without a worse trade";
                if (model == FillModel::kTradeThrough) ASSERT_EQ(r.kind, FillKind::kTradeThrough);
              } else if (m.type == 'A' || m.type == 'U') {
                ASSERT_EQ(r.kind, FillKind::kCrossingAdd);
                ASSERT_NE(r.side, m.side) << "crossing order on our own side";
                const bool crosses = r.side == Side::kBid ? m.px <= o.px : m.px >= o.px;
                ASSERT_TRUE(crosses) << "crossing fill from an order that doesn't cross";
                if (model == FillModel::kTradeThrough) ASSERT_NE(m.px, o.px) << "trade-through needs a strict cross";
              } else {
                FAIL() << "fill caused by message type " << m.type << " (only E, A, U may fill us)";
              }
            }
            ASSERT_LE(sum, m.sh) << "fills exceed the shares of the message that caused them, t=" << t;
          } else {
            // Aggressive fills at an order's arrival (odd time).
            for (const auto& r : fs) {
              ASSERT_EQ(r.kind, FillKind::kAggressive);
              const RandomStrategy::Sent& o = strat.sent.at(r.id);
              ASSERT_TRUE(r.side == Side::kBid ? r.price <= o.px : r.price >= o.px) << "fill beyond limit";
            }
          }
        }
        // Aggressive fills never exceed the displayed contra liquidity within
        // the limit at arrival (test-side book rebuilt from the messages).
        {
          std::map<uint64_t, std::vector<SimReport>> aggr_by_time;
          for (const auto& [t, fs] : fills_at) if (t % 2 == 1) aggr_by_time[t] = fs;
          size_t k = 0;
          char state_now = 'T';
          for (const auto& [t, fs] : aggr_by_time) {
            while (k < f.meta.size() && f.meta[k].ts < t) {
              const Meta& m = f.meta[k++];
              if (m.type == 'H') state_now = m.state;
              // aggregate book by (side, px) from meta: add/remove shares
              if (m.type == 'A') book[{m.side, m.px}] += m.sh;
              else if (m.type == 'E' || m.type == 'C' || m.type == 'X' || m.type == 'D') book[{m.side, m.px}] -= m.sh;
              else if (m.type == 'U') { book[{m.side, m.opx}] -= m.osh; book[{m.side, m.px}] += m.sh; }
            }
            ASSERT_EQ(state_now, 'T') << "aggressive fill while halted";
            std::map<uint64_t, uint64_t> per_order;
            for (const auto& r : fs) per_order[r.id] += r.qty;
            // Per side: the shares all our orders arriving at t took together
            // must fit within the displayed contra liquidity up to the most
            // permissive limit among them (two orders can't take the same shares).
            for (Side sd : {Side::kBid, Side::kAsk}) {
              uint64_t total = 0;
              bool any = false;
              uint32_t loosest = 0;
              for (const auto& [id, q] : per_order) {
                const RandomStrategy::Sent& o = strat.sent.at(id);
                if (o.side != sd) continue;
                uint64_t avail = 0;
                for (const auto& [key, sh] : book)
                  if (key.first != o.side && (o.side == Side::kBid ? key.second <= o.px : key.second >= o.px)) avail += sh;
                ASSERT_LE(q, avail) << "aggressive fill exceeds displayed liquidity, t=" << t;
                total += q;
                if (!any || (sd == Side::kBid ? o.px > loosest : o.px < loosest)) loosest = o.px;
                any = true;
              }
              if (!any) continue;
              uint64_t avail = 0;
              for (const auto& [key, sh] : book)
                if (key.first != sd && (sd == Side::kBid ? key.second <= loosest : key.second >= loosest)) avail += sh;
              ASSERT_LE(total, avail) << "our orders together took more than was displayed, t=" << t;
              ++aggregate_checks;
            }
          }
        }
        // Determinism: an identical run gives identical reports.
        RandomStrategy again(seed * 7 + lat, f.end_ts, 400);
        Simulator sim2(Config{lat, 2, model}, &again);
        sim2.start();
        lob::itch::parse(f.buf.data(), f.buf.size(), sim2);
        sim2.finish();
        ASSERT_EQ(again.reps.size(), strat.reps.size());
        for (size_t i = 0; i < strat.reps.size(); ++i) {
          ASSERT_EQ(again.reps[i].id, strat.reps[i].id);
          ASSERT_EQ(again.reps[i].qty, strat.reps[i].qty);
          ASSERT_EQ(again.reps[i].exch_time, strat.reps[i].exch_time);
        }
      }
    }
  }
  EXPECT_EQ(runs, 150);
  std::printf("property test totals: runs=%d fills=%d aggressive arrival groups checked=%d\n", runs, checked_fills,
              aggregate_checks);
  EXPECT_GT(aggregate_checks, 1000) << "many aggressive arrivals should be checked";
  EXPECT_GT(checked_fills, 5000) << "the property test should exercise many fills";
}
