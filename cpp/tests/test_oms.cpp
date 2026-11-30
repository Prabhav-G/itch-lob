// OMS tests: transition table, order lifecycles through the simulator, every
// pre-trade risk check at its boundary, kill switch, audit log round trip and
// reconstruction, and a property test that no risk limit is ever breached.
#include <gtest/gtest.h>

#include <cstdio>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "itch_builder.hpp"
#include "lob/oms/oms.hpp"

using namespace lob::oms;
using lob::sim::Config;
using lob::sim::FillModel;

namespace {

constexpr uint16_t kLoc = 3;
Msg add(uint64_t ts, uint64_t ref, char side, uint32_t sh, uint32_t px) {
  return Msg('A', 36).hdr(kLoc, 0, ts).be(11, 8, ref).str(19, std::string(1, side)).be(20, 4, sh)
      .str(24, "OMS     ").be(32, 4, px);
}
Msg exec(uint64_t ts, uint64_t ref, uint32_t sh) {
  return Msg('E', 31).hdr(kLoc, 0, ts).be(11, 8, ref).be(19, 4, sh).be(23, 8, 1);
}
Msg del(uint64_t ts, uint64_t ref) { return Msg('D', 19).hdr(kLoc, 0, ts).be(11, 8, ref); }
Msg trading(uint64_t ts) {
  return Msg('H', 25).hdr(kLoc, 0, ts).str(11, "OMS     ").str(19, "T").str(21, "    ");
}

// Algo driven by a script of timed actions; records every update.
struct ScriptAlgo : Algo {
  struct Act { uint64_t at; int kind; Side side; uint32_t px, qty; Tif tif; size_t target; };  // kind 0 send, 1 cancel, 2 kill
  std::vector<Act> acts;
  std::vector<Oms::SendResult> results;
  std::vector<std::pair<uint64_t, State>> updates;  // (order id, state after)
  void on_start(Oms& o) override { for (size_t i = 0; i < acts.size(); ++i) o.timer(acts[i].at, i); }
  void on_timer(Oms& o, uint64_t i) override {
    const Act& a = acts[i];
    if (a.kind == 0) results.push_back(o.send(kLoc, a.side, a.px, a.qty, a.tif));
    else if (a.kind == 1) o.cancel(results.at(a.target).id);
    else o.kill();
  }
  void on_update(Oms&, const OrderView& v, const lob::sim::SimReport&) override { updates.push_back({v.id, v.state}); }
};

struct Run {
  std::unique_ptr<Oms> oms;
  std::unique_ptr<lob::sim::Simulator> sim;
};
Run run(std::initializer_list<Msg> body, ScriptAlgo& a, RiskLimits lim = {}, Config cfg = {}) {
  std::vector<uint8_t> buf;
  auto h = trading(0);
  buf.insert(buf.end(), h.b.begin(), h.b.end());
  for (const Msg& m : body) buf.insert(buf.end(), m.b.begin(), m.b.end());
  Run r;
  r.oms = std::make_unique<Oms>(lim, &a);
  r.sim = std::make_unique<lob::sim::Simulator>(cfg, r.oms.get());
  r.sim->start();
  EXPECT_EQ(lob::itch::parse(buf.data(), buf.size(), *r.sim).status, lob::itch::ParseStatus::kOk);
  r.sim->finish();
  return r;
}
ScriptAlgo::Act buy(uint64_t at, uint32_t px, uint32_t q, Tif t = Tif::kDay) { return {at, 0, Side::kBid, px, q, t, 0}; }
ScriptAlgo::Act sell(uint64_t at, uint32_t px, uint32_t q, Tif t = Tif::kDay) { return {at, 0, Side::kAsk, px, q, t, 0}; }
ScriptAlgo::Act cxl(uint64_t at, size_t target) { return {at, 1, Side::kBid, 0, 0, Tif::kDay, target}; }
ScriptAlgo::Act killsw(uint64_t at) { return {at, 2, Side::kBid, 0, 0, Tif::kDay, 0}; }

}  // namespace

// ---- transition table vs an independently written truth table ----
TEST(Oms, TransitionTableMatchesSpecification) {
  using S = State;
  using E = Event;
  // Expected next state for (state, event); 'X' = illegal. Columns:
  // Ack, FillPartial, FillLast, CancelSent, Cancelled, Reject, CancelReject
  const char* table[7] = {
      /* PendingNew      */ "A X X C X R X",
      /* Acked           */ "X P F C K X X",
      /* PartiallyFilled */ "X P F C K X X",
      /* PendingCancel   */ "C C F X K R *",  // '*' = Acked or PartiallyFilled depending on fills
      /* Filled          */ "X X X X X X F",
      /* Cancelled       */ "X X X X X X K",
      /* Rejected        */ "X X X X X X R"};
  auto decode = [](char c, bool any_filled) -> std::pair<bool, S> {
    switch (c) {
      case 'A': return {true, S::kAcked};
      case 'P': return {true, S::kPartiallyFilled};
      case 'F': return {true, S::kFilled};
      case 'C': return {true, S::kPendingCancel};
      case 'K': return {true, S::kCancelled};
      case 'R': return {true, S::kRejected};
      case '*': return {true, any_filled ? S::kPartiallyFilled : S::kAcked};
      default: return {false, S::kPendingNew};
    }
  };
  int legal = 0;
  for (int si = 0; si < kNumStates; ++si)
    for (int ei = 0; ei < kNumEvents; ++ei)
      for (bool filled : {false, true}) {
        const char c = table[si][2 * ei];
        auto [ok, want] = decode(c, filled);
        const Transition t = next_state(static_cast<S>(si), static_cast<E>(ei), filled);
        ASSERT_EQ(t.legal, ok) << name(static_cast<S>(si)) << " event " << ei;
        if (ok) { ASSERT_EQ(t.next, want) << name(static_cast<S>(si)) << " event " << ei; ++legal; }
        else ASSERT_EQ(t.next, static_cast<S>(si)) << "illegal transition must not change state";
      }
  EXPECT_EQ(legal, 2 * 20);  // 20 legal (state, event) pairs, checked for both fill flags
}

// ---- lifecycles through the simulator ----
TEST(Oms, RestingOrderFillsInPartsThenCompletes) {
  ScriptAlgo a;
  a.acts = {buy(15, 100, 10)};
  auto r = run({add(10, 1, 'B', 50, 99), add(11, 2, 'S', 50, 101),
                add(20, 3, 'S', 4, 100), add(30, 4, 'S', 6, 100)}, a);  // two crossing adds
  const OrderView* o = r.oms->order(a.results[0].id);
  ASSERT_NE(o, nullptr);
  EXPECT_EQ(o->state, State::kFilled);
  EXPECT_EQ(o->filled, 10u);
  EXPECT_EQ(r.oms->position(kLoc), 10);
  EXPECT_EQ(r.oms->open_orders(), 0u);
  std::vector<State> seen;
  for (auto& [id, st] : a.updates) seen.push_back(st);
  EXPECT_EQ(seen, (std::vector<State>{State::kAcked, State::kPartiallyFilled, State::kFilled}));
  EXPECT_EQ(r.oms->stats().illegal, 0u);
}

TEST(Oms, IocRemainderEndsCancelled) {
  ScriptAlgo a;
  a.acts = {buy(15, 101, 30, Tif::kIOC)};
  auto r = run({add(10, 1, 'S', 12, 101)}, a);
  const OrderView* o = r.oms->order(a.results[0].id);
  EXPECT_EQ(o->state, State::kCancelled);
  EXPECT_EQ(o->filled, 12u);
  EXPECT_EQ(r.oms->open_orders(), 0u);
  EXPECT_EQ(r.oms->stats().illegal, 0u);
}

TEST(Oms, CancelSentBeforeTheAckArrives) {
  ScriptAlgo a;
  a.acts = {buy(15, 99, 10), cxl(16, 0)};  // cancel 1 ns after sending, before the ack returns
  auto r = run({add(10, 1, 'B', 5, 99), add(11, 2, 'S', 5, 101), add(100, 3, 'B', 1, 90)}, a, {}, Config{5, 5, FillModel::kQueue});
  const OrderView* o = r.oms->order(a.results[0].id);
  EXPECT_EQ(o->state, State::kCancelled);
  std::vector<State> seen;
  for (auto& [id, st] : a.updates) seen.push_back(st);
  // the ack arrives while PendingCancel (stays PendingCancel), then the cancel confirms
  EXPECT_EQ(seen, (std::vector<State>{State::kPendingCancel, State::kCancelled}));
  EXPECT_EQ(r.oms->stats().illegal, 0u);
}

TEST(Oms, CancelThatLosesTheRaceToAFillIsHarmless) {
  ScriptAlgo a;
  // order fully fills on arrival (t=20+5); our cancel sent at t=22 arrives at 27: too late
  a.acts = {buy(20, 101, 10, Tif::kDay), cxl(22, 0)};
  auto r = run({add(10, 1, 'S', 50, 101), add(100, 2, 'B', 1, 90)}, a, {}, Config{5, 5, FillModel::kQueue});
  const OrderView* o = r.oms->order(a.results[0].id);
  EXPECT_EQ(o->state, State::kFilled);
  EXPECT_EQ(o->filled, 10u);
  EXPECT_EQ(r.oms->position(kLoc), 10);
  EXPECT_EQ(r.oms->stats().illegal, 0u);
  bool cancel_rejected_logged = false;
  for (const auto& rec : r.oms->log().records())
    if (rec.event == static_cast<uint8_t>(AuditEvent::kCancelRejected)) cancel_rejected_logged = true;
  EXPECT_TRUE(cancel_rejected_logged);
}

// ---- risk checks, each at its boundary ----
namespace {
std::vector<RiskReason> reasons(const ScriptAlgo& a) {
  std::vector<RiskReason> v;
  for (auto& r : a.results) v.push_back(r.ok ? RiskReason::kNone : r.reason);
  return v;
}
const std::initializer_list<Msg> kQuote = {add(10, 1, 'B', 500, 100), add(11, 2, 'S', 500, 102)};  // mid 101
}  // namespace

TEST(Risk, OrderSize) {
  ScriptAlgo a;
  RiskLimits lim; lim.max_order_qty = 100;
  a.acts = {buy(20, 100, 100), buy(21, 100, 101)};
  run(kQuote, a, lim);
  EXPECT_EQ(reasons(a), (std::vector<RiskReason>{RiskReason::kNone, RiskReason::kOrderSize}));
}

TEST(Risk, BadOrder) {
  ScriptAlgo a;
  a.acts = {buy(20, 100, 0), buy(21, 0, 5)};
  run(kQuote, a);
  EXPECT_EQ(reasons(a), (std::vector<RiskReason>{RiskReason::kBadOrder, RiskReason::kBadOrder}));
}

TEST(Risk, WorstCasePositionCountsOpenOrders) {
  ScriptAlgo a;
  RiskLimits lim; lim.max_position = 100;
  // 60 open + 40 = 100 ok; another 1 would make worst case 101; after cancelling 60, allowed
  a.acts = {buy(20, 100, 60), buy(21, 100, 40), buy(22, 100, 1), cxl(23, 0), buy(30, 100, 1),
            sell(31, 102, 100), sell(32, 102, 1)};
  run(kQuote, a, lim);
  EXPECT_EQ(reasons(a), (std::vector<RiskReason>{RiskReason::kNone, RiskReason::kNone, RiskReason::kPosition,
                                                 RiskReason::kNone, RiskReason::kNone, RiskReason::kPosition}));
}

TEST(Risk, PriceBand) {
  ScriptAlgo a;
  RiskLimits lim; lim.price_band_bps = 100;  // 1% of mid 101 = 1.01
  a.acts = {buy(20, 100, 1), buy(21, 99, 1), sell(22, 102, 1), sell(23, 103, 1)};
  run(kQuote, a, lim);
  EXPECT_EQ(reasons(a), (std::vector<RiskReason>{RiskReason::kNone, RiskReason::kPriceBand, RiskReason::kNone,
                                                 RiskReason::kPriceBand}));
}

TEST(Risk, NoReferencePriceRejects) {
  ScriptAlgo a;
  a.acts = {buy(20, 100, 1)};
  run({add(100, 1, 'B', 1, 90)}, a);  // book empty at t=20
  EXPECT_EQ(reasons(a), (std::vector<RiskReason>{RiskReason::kNoReference}));
}

TEST(Risk, MaxOpenOrders) {
  ScriptAlgo a;
  RiskLimits lim; lim.max_open_orders = 2;
  a.acts = {buy(20, 100, 1), buy(21, 100, 1), buy(22, 100, 1), cxl(23, 0), buy(30, 100, 1)};
  run(kQuote, a, lim);
  EXPECT_EQ(reasons(a), (std::vector<RiskReason>{RiskReason::kNone, RiskReason::kNone, RiskReason::kMaxOpen,
                                                 RiskReason::kNone}));
}

TEST(Risk, ThrottleCountsCancelsButNeverBlocksThem) {
  ScriptAlgo a;
  RiskLimits lim; lim.max_msgs = 3; lim.msg_window_ns = 100;
  // 2 news + 1 cancel = 3 msgs in window: the next new order is throttled,
  // the second cancel still goes out; after the window passes, new orders work again.
  a.acts = {buy(20, 100, 1), buy(21, 100, 1), cxl(22, 0), buy(23, 100, 1), cxl(24, 1), buy(200, 100, 1)};
  auto r = run(kQuote, a, lim);
  EXPECT_EQ(reasons(a), (std::vector<RiskReason>{RiskReason::kNone, RiskReason::kNone, RiskReason::kThrottle,
                                                 RiskReason::kNone}));
  EXPECT_EQ(r.oms->stats().cancels_sent, 2u);
}

TEST(Risk, KillSwitchCancelsEverythingAndBlocksNewOrders) {
  ScriptAlgo a;
  a.acts = {buy(20, 100, 5), sell(21, 102, 5), killsw(30), buy(40, 100, 1)};
  auto r = run(kQuote, a);
  EXPECT_EQ(reasons(a).back(), RiskReason::kKillSwitch);
  EXPECT_EQ(r.oms->order(a.results[0].id)->state, State::kCancelled);
  EXPECT_EQ(r.oms->order(a.results[1].id)->state, State::kCancelled);
  EXPECT_EQ(r.oms->open_orders(), 0u);
  EXPECT_TRUE(r.oms->killed());
}

// ---- audit log ----
TEST(Audit, RoundTripAndReconstruction) {
  ScriptAlgo a;
  a.acts = {buy(15, 102, 30, Tif::kIOC), sell(16, 100, 20), buy(17, 100, 7)};
  auto r = run({add(10, 1, 'S', 12, 102), add(11, 2, 'B', 40, 100), exec(40, 2, 40)}, a);
  const auto& recs = r.oms->log().records();
  ASSERT_GT(recs.size(), 5u);
  const std::string path = ::testing::TempDir() + "/audit_test.bin";
  r.oms->log().write(path);
  const auto back = AuditLog::read(path);
  ASSERT_EQ(back.size(), recs.size());
  ASSERT_EQ(std::memcmp(back.data(), recs.data(), recs.size() * sizeof(AuditRecord)), 0);
  Reconstruction rc = reconstruct(back);
  EXPECT_EQ(rc.position[kLoc], r.oms->position(kLoc));
  for (auto& res : a.results)
    if (res.ok) EXPECT_EQ(rc.filled[res.id], r.oms->order(res.id)->filled) << res.id;
  std::remove(path.c_str());
}

// ---- property test: no limit is ever breached ----
namespace {

std::vector<uint8_t> random_flow(uint64_t seed, int n) {
  std::mt19937_64 rng(seed);
  std::vector<uint8_t> buf;
  std::map<uint64_t, std::pair<char, uint32_t>> live;  // ref -> (side, shares)
  uint64_t ts = 2, next = 1;
  auto emit = [&](const Msg& m) { buf.insert(buf.end(), m.b.begin(), m.b.end()); ts += 2 * (1 + rng() % 3); };
  emit(trading(ts));
  for (int i = 0; i < n; ++i) {
    const int op = static_cast<int>(rng() % 10);
    if (op < 5 || live.empty()) {
      const bool bid = rng() % 2;
      const uint32_t px = bid ? 96 + static_cast<uint32_t>(rng() % 4) : 101 + static_cast<uint32_t>(rng() % 4);
      const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 80);
      emit(add(ts, next, bid ? 'B' : 'S', sh, px));
      live[next++] = {bid ? 'B' : 'S', sh};
    } else {
      auto it = live.begin();
      std::advance(it, static_cast<long>(rng() % live.size()));
      if (op < 8) {
        const uint32_t q = 1 + static_cast<uint32_t>(rng() % it->second.second);
        emit(exec(ts, it->first, q));
        if ((it->second.second -= q) == 0) live.erase(it);
      } else {
        emit(del(ts, it->first));
        live.erase(it);
      }
    }
  }
  return buf;
}

struct RandomAlgo : Algo {
  std::mt19937_64 rng;
  uint64_t end, kill_at;
  int n;
  std::vector<uint64_t> ids;
  uint64_t checks = 0, band_checks = 0;
  bool violated = false;
  std::string why;
  RandomAlgo(uint64_t s, uint64_t e, int count, uint64_t k) : rng(s), end(e), kill_at(k), n(count) {}
  void on_start(Oms& o) override {
    for (int i = 0; i < n; ++i) o.timer(1 + 2 * (rng() % (end / 2)), static_cast<uint64_t>(i));
    o.timer(kill_at, ~0ull);
  }
  void on_timer(Oms& o, uint64_t tag) override {
    if (tag == ~0ull) { o.kill(); return; }
    if (!ids.empty() && rng() % 3 == 0) { o.cancel(ids[rng() % ids.size()]); return; }
    const Side s = rng() % 2 ? Side::kBid : Side::kAsk;
    const uint32_t px = 95 + static_cast<uint32_t>(rng() % 11);
    const uint32_t q = 1 + static_cast<uint32_t>(rng() % 120);
    // Reference price as the test sees it, computed here (not by the OMS).
    const auto& st = o.sim().book().stock(kLoc);
    const bool has_bid = !st.bids.empty(), has_ask = !st.asks.empty();
    const double ref = has_bid && has_ask ? (static_cast<double>(st.bids.best().price) + st.asks.best().price) / 2.0
                       : has_bid          ? static_cast<double>(st.bids.best().price)
                       : has_ask          ? static_cast<double>(st.asks.best().price)
                                          : 0.0;
    auto r = o.send(kLoc, s, px, q, rng() % 3 ? Tif::kDay : Tif::kIOC);
    if (r.ok) {
      ids.push_back(r.id);
      ++band_checks;
      if (ref == 0.0) { violated = true; why = "order sent with no reference price"; }
      else if (std::fabs(px - ref) / ref * 1e4 > o.limits().price_band_bps) { violated = true; why = "price band"; }
    }
    check(o);
  }
  void on_update(Oms& o, const OrderView&, const lob::sim::SimReport&) override { check(o); }
  void check(Oms& o) {
    ++checks;
    if (std::llabs(o.position(kLoc)) > o.limits().max_position) { violated = true; why = "position"; }
    if (o.open_orders() > o.limits().max_open_orders) { violated = true; why = "open orders"; }
  }
};

}  // namespace

TEST(Risk, PropertyLimitsNeverBreachedAndLogReconstructs) {
  uint64_t total_fills = 0, total_risk_rejects = 0, total_band_checks = 0;
  for (uint64_t seed = 1; seed <= 40; ++seed) {
    const auto buf = random_flow(seed, 2500);
    std::mt19937_64 rng(seed * 31);
    RiskLimits lim;
    lim.max_order_qty = 40 + static_cast<uint32_t>(rng() % 80);
    lim.max_position = 50 + static_cast<int64_t>(rng() % 150);
    lim.price_band_bps = 100 + static_cast<double>(rng() % 400);
    lim.max_open_orders = 1 + static_cast<uint32_t>(rng() % 8);
    lim.max_msgs = 2 + static_cast<uint32_t>(rng() % 10);
    lim.msg_window_ns = 20 + rng() % 200;
    const uint64_t end = 2 * 2500 * 3;
    RandomAlgo algo(seed, end, 600, rng() % 2 ? end / 2 + 1 : end * 10);  // half the runs hit the kill switch
    Oms oms(lim, &algo);
    lob::sim::Simulator sim(Config{static_cast<uint64_t>(rng() % 3) * 2, 2,
                                   static_cast<FillModel>(rng() % 3)}, &oms);
    sim.start();
    ASSERT_EQ(lob::itch::parse(buf.data(), buf.size(), sim).status, lob::itch::ParseStatus::kOk);
    sim.finish();
    ASSERT_FALSE(algo.violated) << "seed " << seed << ": " << algo.why;
    ASSERT_GT(algo.checks, 100u);
    total_band_checks += algo.band_checks;
    ASSERT_EQ(oms.stats().illegal, 0u) << "seed " << seed;
    // Throttle: every new order went out with fewer than max_msgs messages in its window.
    const auto& recs = oms.log().records();
    std::deque<uint64_t> win;
    bool after_kill = false;
    for (const auto& r : recs) {
      const auto e = static_cast<AuditEvent>(r.event);
      if (e == AuditEvent::kKill) after_kill = true;
      if (e != AuditEvent::kNewSent && e != AuditEvent::kCancelSent) continue;
      while (!win.empty() && win.front() + lim.msg_window_ns <= r.time) win.pop_front();
      if (e == AuditEvent::kNewSent) {
        ASSERT_LT(win.size(), lim.max_msgs) << "throttle breached, seed " << seed;
        ASSERT_FALSE(after_kill) << "new order after kill switch, seed " << seed;
        ASSERT_LE(r.qty, lim.max_order_qty);
      }
      win.push_back(r.time);
    }
    // The log alone reproduces positions and per-order fills.
    Reconstruction rc = reconstruct(recs);
    ASSERT_EQ(rc.position[kLoc], oms.position(kLoc)) << "seed " << seed;
    for (uint64_t id : algo.ids) {
      const OrderView* v = oms.order(id);
      ASSERT_EQ(rc.filled[id], v->filled) << "seed " << seed;
      ASSERT_LE(v->filled, v->qty);
      if (v->state == State::kFilled) ASSERT_EQ(v->filled, v->qty);
      if (v->state == State::kCancelled) ASSERT_EQ(v->filled + rc.cancelled[id], v->qty) << "seed " << seed;
    }
    total_fills += rc.fills;
    total_risk_rejects += rc.risk_rejects;
  }
  std::printf("property test totals: 40 seeds, fills=%llu risk_rejects=%llu accepted_orders_band_checked=%llu\n",
              static_cast<unsigned long long>(total_fills), static_cast<unsigned long long>(total_risk_rejects),
              static_cast<unsigned long long>(total_band_checks));
  EXPECT_GT(total_fills, 1000u) << "property test should exercise many fills";
  EXPECT_GT(total_risk_rejects, 1000u) << "and many risk rejects";
  EXPECT_GT(total_band_checks, 1000u) << "and many accepted orders checked against the price band";
}
