// Execution simulator tests: queue position, fill models, crossing adds and
// replaces, aggressive orders and liquidity consumption, latency, cancels,
// determinism, and "no shadow orders => replay identical to the plain book".
#include <gtest/gtest.h>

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

TEST(Sim, PriceImprovedExecutionsNeverFillUs) {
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
