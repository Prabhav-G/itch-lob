// M5 step 5.4 strategy tests: entry threshold, aggressive round trips on both
// sides, one trade per symbol at a time, exit retries and stranded shares,
// the passive exit (filled early, or cancelled then crossed), halted symbols,
// the OMS position limit, the decision seeing exactly the messages stamped at
// or before it, and the audit log attributing every order to its trade.
#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "itch_builder.hpp"
#include "lob/research/ofi_strategy.hpp"

using namespace lob::research;
using lob::oms::AuditEvent;
using lob::oms::RiskLimits;
using lob::sim::Config;
using lob::sim::FillModel;

namespace {

constexpr uint16_t kLoc = 9;
constexpr uint32_t kBid = 999'900, kAsk = 1'000'000;  // $99.99 / $100.00

Msg directory(uint64_t ts) {
  return Msg('R', 39).hdr(kLoc, 0, ts).str(11, "ALGO    ").str(19, "Q").str(20, "N").be(21, 4, 100);
}
Msg trading(uint64_t ts, char st = 'T') {
  return Msg('H', 25).hdr(kLoc, 0, ts).str(11, "ALGO    ").str(19, std::string(1, st)).str(21, "    ");
}
Msg add(uint64_t ts, uint64_t ref, char side, uint32_t sh, uint32_t px) {
  return Msg('A', 36).hdr(kLoc, 0, ts).be(11, 8, ref).str(19, std::string(1, side)).be(20, 4, sh)
      .str(24, "ALGO    ").be(32, 4, px);
}
Msg exec(uint64_t ts, uint64_t ref, uint32_t sh) {
  return Msg('E', 31).hdr(kLoc, 0, ts).be(11, 8, ref).be(19, 4, sh).be(23, 8, 1);
}
Msg del(uint64_t ts, uint64_t ref) { return Msg('D', 19).hdr(kLoc, 0, ts).be(11, 8, ref); }

struct Run {
  std::unique_ptr<OfiStrategy> s;
  std::unique_ptr<lob::oms::Oms> oms;
  std::unique_ptr<lob::sim::Simulator> sim;
  const Trade& tr(size_t i = 0) const { return s->trades().at(i); }
};

StratParams base() {
  StratParams p;
  p.theta = 1.0;
  p.hold_ns = 1000;
  p.retry_gap_ns = 100;
  p.take_bps = 0;
  return p;
}

Run run(const std::vector<Msg>& body, StratParams prm, std::vector<Candidate> c, Config cfg = {},
        RiskLimits lim = [] { RiskLimits l; l.max_position = 100; return l; }(), bool start_trading = true) {
  std::vector<uint8_t> buf;
  std::vector<Msg> head{directory(0)};
  if (start_trading) head.push_back(trading(1));
  for (const Msg& m : head) buf.insert(buf.end(), m.b.begin(), m.b.end());
  for (const Msg& m : body) buf.insert(buf.end(), m.b.begin(), m.b.end());
  Run r;
  r.s = std::make_unique<OfiStrategy>(prm, std::move(c));
  r.oms = std::make_unique<lob::oms::Oms>(lim, r.s.get());
  r.sim = std::make_unique<lob::sim::Simulator>(cfg, r.oms.get());
  r.sim->start();
  EXPECT_EQ(lob::itch::parse(buf.data(), buf.size(), *r.sim).status, lob::itch::ParseStatus::kOk);
  r.sim->finish();
  EXPECT_EQ(r.oms->stats().illegal, 0u);
  return r;
}

std::vector<Msg> book(uint32_t ask_sh = 100'000, uint32_t bid_sh = 100'000) {
  return {add(2, 1, 'S', ask_sh, kAsk), add(3, 2, 'B', bid_sh, kBid), add(5000, 99, 'B', 1, kBid - 10'000)};
}

Candidate cand(uint64_t t, double yhat, double c = 1.0) { return Candidate{"ALGO", t, yhat, c}; }

}  // namespace

TEST(OfiStrategy, BuySignalRoundTripsAggressively) {
  auto r = run(book(), base(), {cand(100, 2.0)});
  ASSERT_EQ(r.s->trades().size(), 1u);
  const Trade& t = r.tr();
  EXPECT_EQ(t.side, Side::kBid);
  EXPECT_EQ(t.status, TStatus::kDone);
  EXPECT_EQ(t.entry_filled, 100u);
  EXPECT_EQ(t.entry_notional, 100ull * kAsk);
  EXPECT_EQ(t.exit_filled, 100u);
  EXPECT_EQ(t.exit_notional, 100ull * kBid);
  EXPECT_EQ(t.exit_aggressive, 100u);
  EXPECT_EQ(t.exit_passive, 0u);
  EXPECT_EQ(t.exit_attempts, 1u);
  EXPECT_EQ(t.stranded, 0u);
  EXPECT_EQ(t.sig_bid, kBid);
  EXPECT_EQ(t.sig_ask, kAsk);
  EXPECT_EQ(t.end_ns, 1100u) << "exit at decision time + hold";
  EXPECT_EQ(r.oms->position(kLoc), 0);
}

TEST(OfiStrategy, SellSignalMirrors) {
  auto r = run(book(), base(), {cand(100, -2.0)});
  const Trade& t = r.tr();
  EXPECT_EQ(t.side, Side::kAsk);
  EXPECT_EQ(t.entry_notional, 100ull * kBid);
  EXPECT_EQ(t.exit_notional, 100ull * kAsk);
  EXPECT_EQ(r.oms->position(kLoc), 0);
}

TEST(OfiStrategy, ThresholdIsStrictAndScalesWithTheta) {
  StratParams p = base();
  p.theta = 1.5;
  // |yhat| must exceed theta * c: 1.5 (equal) and -1.4 don't, 1.6 does
  auto r = run(book(), p, {cand(100, 1.5), cand(2000, -1.4), cand(4000, 1.6)});
  EXPECT_EQ(r.s->stats().candidates, 3u);
  EXPECT_EQ(r.s->stats().below_threshold, 2u);
  ASSERT_EQ(r.s->trades().size(), 1u);
  EXPECT_EQ(r.tr().t_ns, 4000u);
}

TEST(OfiStrategy, OneTradePerSymbolAtATime) {
  // a signal while holding is skipped; one after the exit trades again
  auto r = run(book(), base(), {cand(100, 2.0), cand(600, -2.0), cand(1100, 2.0), cand(1200, -2.0)});
  EXPECT_EQ(r.s->stats().skipped_busy, 2u) << "600 (holding) and 1100 (exit IOC in flight at the same instant)";
  ASSERT_EQ(r.s->trades().size(), 2u);
  EXPECT_EQ(r.tr(1).t_ns, 1200u);
  EXPECT_EQ(r.tr(1).side, Side::kAsk);
  EXPECT_EQ(r.oms->position(kLoc), 0);
}

TEST(OfiStrategy, ExitRetriesThenStrandsAtTheMid) {
  // the bid disappears after the entry: every exit attempt finds no contra side
  auto body = book();
  body.insert(body.begin() + 2, del(500, 2));
  auto r = run(body, base(), {cand(100, 2.0)});
  const Trade& t = r.tr();
  EXPECT_EQ(t.entry_filled, 100u);
  EXPECT_EQ(t.exit_filled, 0u);
  EXPECT_EQ(t.exit_attempts, 11u) << "the first try plus 10 retries";
  EXPECT_EQ(t.stranded, 100u);
  EXPECT_EQ(t.end_ns, 1100u + 10 * 100u);
  EXPECT_EQ(t.mark_bid, 0u);
  EXPECT_EQ(t.mark_ask, kAsk);
  EXPECT_EQ(r.oms->position(kLoc), 100) << "stranded shares stay in the OMS position";
}

TEST(OfiStrategy, PartialExitIsRetriedUntilFilled) {
  // only 40 shares bid at the exit; a new 100-share bid arrives before the 2nd retry
  std::vector<Msg> body{add(2, 1, 'S', 100'000, kAsk), add(3, 2, 'B', 40, kBid), add(1250, 3, 'B', 100, kBid)};
  auto r = run(body, base(), {cand(100, 2.0)});
  const Trade& t = r.tr();
  EXPECT_EQ(t.exit_filled, 100u);
  EXPECT_EQ(t.exit_notional, 100ull * kBid);
  EXPECT_EQ(t.exit_attempts, 3u) << "1100: 40 filled; 1200: nothing left to take; 1300: 60 filled";
  EXPECT_EQ(t.stranded, 0u);
  EXPECT_EQ(t.end_ns, 1300u);
}

TEST(OfiStrategy, PassiveExitFillsBeforeTheHoldEnds) {
  StratParams p = base();
  p.passive_exit = true;
  // touch model: an execution at our ask price fills our resting sell
  auto r = run({add(2, 1, 'S', 1000, kAsk), add(3, 2, 'B', 1000, kBid), exec(500, 1, 300)}, p, {cand(100, 2.0)},
               Config{0, 0, FillModel::kTouch});
  const Trade& t = r.tr();
  EXPECT_EQ(t.entry_filled, 100u);
  EXPECT_EQ(t.exit_passive, 100u);
  EXPECT_EQ(t.exit_aggressive, 0u);
  EXPECT_EQ(t.exit_notional, 100ull * kAsk) << "sold at the ask we paid: no spread paid";
  EXPECT_EQ(t.exit_attempts, 0u);
  EXPECT_EQ(t.end_ns, 500u);
  EXPECT_EQ(r.oms->position(kLoc), 0);
}

TEST(OfiStrategy, PassiveExitIsCancelledThenCrossed) {
  StratParams p = base();
  p.passive_exit = true;
  auto r = run(book(), p, {cand(100, 2.0)});  // queue model, no executions: the resting sell never fills
  const Trade& t = r.tr();
  EXPECT_EQ(t.exit_passive, 0u);
  EXPECT_EQ(t.exit_aggressive, 100u);
  EXPECT_EQ(t.exit_notional, 100ull * kBid);
  EXPECT_EQ(t.exit_attempts, 1u);
  EXPECT_EQ(r.oms->position(kLoc), 0);
  uint64_t cancels = 0;
  for (const auto& rec : r.oms->log().records()) cancels += rec.event == static_cast<uint8_t>(AuditEvent::kCancelled);
  EXPECT_EQ(cancels, 1u);
}

TEST(OfiStrategy, NoEntryWhileHaltedOrWithoutContraSide) {
  // not trading at 100 (no 'T' yet); trading from 300 but no ask at 400; ask back at 600
  std::vector<Msg> body{add(2, 2, 'B', 1000, kBid), trading(300), add(600, 1, 'S', 1000, kAsk)};
  auto r = run(body, base(), {cand(100, 2.0), cand(400, 2.0), cand(700, 2.0)}, Config{}, [] {
    RiskLimits l; l.max_position = 100; return l; }(), false);
  EXPECT_EQ(r.s->stats().skipped_no_market, 2u);
  ASSERT_EQ(r.s->trades().size(), 1u);
  EXPECT_EQ(r.tr().t_ns, 700u);
}

TEST(OfiStrategy, OmsPositionLimitRejectsAnOversizedEntry) {
  RiskLimits l;
  l.max_position = 50;
  auto r = run(book(), base(), {cand(100, 2.0), cand(300, 2.0)}, Config{}, l);
  EXPECT_EQ(r.s->stats().risk_rejects, 2u);
  ASSERT_EQ(r.s->trades().size(), 2u) << "a rejected entry frees the symbol for the next signal";
  EXPECT_EQ(r.tr().status, TStatus::kRejected);
  EXPECT_EQ(r.oms->stats().sent, 0u);
}

TEST(OfiStrategy, DecisionSeesMessagesAtItsTimestampButNotLater) {
  // asks at kAsk and kAsk+100; at exactly t=100 the kAsk order is deleted; at 101
  // the ask moves up again. (A timer at t runs after the first message stamped t,
  // so this holds for one message per ns; see ofi_strategy.hpp.)
  std::vector<Msg> body{add(2, 1, 'S', 1000, kAsk), add(2, 3, 'S', 1000, kAsk + 100), add(3, 2, 'B', 1000, kBid),
                        del(100, 1), del(101, 3), add(101, 4, 'S', 1000, kAsk + 200)};
  auto r = run(body, base(), {cand(100, 2.0)});
  ASSERT_EQ(r.s->trades().size(), 1u);
  EXPECT_EQ(r.tr().sig_ask, kAsk + 100);
  EXPECT_EQ(r.tr().entry_notional, 100ull * (kAsk + 100)) << "zero latency: fills against the book at t";
  // with 5 ns of latency the order arrives after the 101 update
  auto r2 = run(body, base(), {cand(100, 2.0)}, Config{5, 0, FillModel::kQueue});
  ASSERT_EQ(r2.s->trades().size(), 1u);
  EXPECT_EQ(r2.tr().sig_ask, kAsk + 100);
  EXPECT_EQ(r2.tr().entry_filled, 0u) << "limit kAsk+100 (take_bps 0) no longer marketable at 105";
  EXPECT_EQ(r2.tr().status, TStatus::kNoFill);
}

TEST(OfiStrategy, AuditLogAttributesEveryOrderToItsTrade) {
  auto r = run(book(), base(), {cand(100, 2.0), cand(1500, -2.0)});
  ASSERT_EQ(r.s->trades().size(), 2u);
  uint64_t fills[3] = {};
  for (const auto& rec : r.oms->log().records()) {
    ASSERT_TRUE(rec.tag == 1 || rec.tag == 2) << "every record carries its trade";
    if (rec.event == static_cast<uint8_t>(AuditEvent::kFill)) fills[rec.tag] += rec.qty;
  }
  EXPECT_EQ(fills[1], 200u);
  EXPECT_EQ(fills[2], 200u);
}

TEST(OfiStrategy, HoldIsMeasuredFromTheDecisionTime) {
  // 5 ns each way: the entry report arrives at 110, but the exit is sent at 100 + hold
  // and its last report arrives 10 ns later
  auto r = run(book(), base(), {cand(100, 2.0)}, Config{5, 5, FillModel::kQueue});
  ASSERT_EQ(r.s->trades().size(), 1u);
  EXPECT_EQ(r.tr().exit_filled, 100u);
  EXPECT_EQ(r.tr().end_ns, 1110u);
}

TEST(OfiStrategy, PartialEntryIsThePosition) {
  // only 40 shares offered at the signal: the IOC fills 40, and 40 are exited
  auto r = run({add(2, 1, 'S', 40, kAsk), add(3, 2, 'B', 1000, kBid)}, base(), {cand(100, 2.0)});
  ASSERT_EQ(r.s->trades().size(), 1u);
  EXPECT_EQ(r.tr().entry_filled, 40u);
  EXPECT_EQ(r.tr().exit_filled, 40u);
  EXPECT_EQ(r.tr().status, TStatus::kDone);
  EXPECT_EQ(r.oms->position(kLoc), 0);
}
