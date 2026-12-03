// Execution algorithm tests (M4d): TWAP slicing and carry-over, POV
// participation, VWAP along a volume curve, passive-then-aggressive pegging / crossing / drift, the
// deadline cleanup, market snapshots, and a property test over random flows,
// parents, fill models and latencies (never over-committed, never overfilled,
// children only in the parent's window and on its side, the audit log
// attributes every fill to its parent, deterministic reruns).
#include <gtest/gtest.h>

#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "itch_builder.hpp"
#include "lob/algo/exec_algos.hpp"

using namespace lob::algo;
using lob::oms::AuditEvent;
using lob::oms::AuditRecord;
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
  std::unique_ptr<Runner> runner;
  std::unique_ptr<lob::oms::Oms> oms;
  std::unique_ptr<lob::sim::Simulator> sim;
  const ParentResult& res(size_t i = 0) const { return runner->results().at(i); }
  // Audit records of one event type for a parent (tag), in order.
  std::vector<AuditRecord> recs(AuditEvent e, uint64_t tag = 1) const {
    std::vector<AuditRecord> v;
    for (const auto& r : oms->log().records())
      if (r.event == static_cast<uint8_t>(e) && r.tag == tag) v.push_back(r);
    return v;
  }
};

Run run(const std::vector<Msg>& body, Params prm, std::vector<Parent> parents, Config cfg = {},
        RiskLimits lim = {}) {
  std::vector<uint8_t> buf;
  for (const Msg& m : {directory(0), trading(1)}) buf.insert(buf.end(), m.b.begin(), m.b.end());
  for (const Msg& m : body) buf.insert(buf.end(), m.b.begin(), m.b.end());
  Run r;
  r.runner = std::make_unique<Runner>(prm, std::move(parents));
  r.oms = std::make_unique<lob::oms::Oms>(lim, r.runner.get());
  r.sim = std::make_unique<lob::sim::Simulator>(cfg, r.oms.get());
  r.sim->start();
  EXPECT_EQ(lob::itch::parse(buf.data(), buf.size(), *r.sim).status, lob::itch::ParseStatus::kOk);
  r.sim->finish();
  EXPECT_EQ(r.oms->stats().illegal, 0u);
  return r;
}

Parent buy(uint32_t qty, uint64_t start, uint64_t end) { return Parent{1, "ALGO", Side::kBid, qty, start, end}; }
Parent sell(uint32_t qty, uint64_t start, uint64_t end) { return Parent{1, "ALGO", Side::kAsk, qty, start, end}; }

// A two-sided book: deep ask at kAsk, bid at kBid.
std::vector<Msg> book(uint32_t ask_sh = 100'000, uint32_t bid_sh = 100'000) {
  return {add(2, 1, 'S', ask_sh, kAsk), add(3, 2, 'B', bid_sh, kBid)};
}

}  // namespace

// ---------------- TCA benchmarks ----------------
// The results carry the quote at each fill (summed as qty x (bid + ask), split
// passive / aggressive) and the quote at the deadline.
TEST(Tca, AggressiveFillQuotesAndDeadlineQuote) {
  Params prm;
  prm.kind = Kind::kTwap;
  prm.twap_slices = 1;
  prm.take_bps = 0;
  auto body = book();
  body.push_back(add(500, 7, 'B', 10, kBid + 100));  // bid improves before the deadline
  auto r = run(body, prm, {buy(100, 10, 1000)});
  EXPECT_EQ(r.res().filled, 100u);
  EXPECT_EQ(r.res().quote_sum_aggressive, 100ull * (kBid + kAsk));
  EXPECT_EQ(r.res().quote_sum_passive, 0u);
  EXPECT_EQ(r.res().unquoted_shares, 0u);
  EXPECT_EQ(r.res().end_bid, kBid + 100);
  EXPECT_EQ(r.res().end_ask, kAsk);
}

TEST(Tca, PassiveFillQuoteAndOneSidedDeadlineQuote) {
  Params prm;
  prm.kind = Kind::kPassiveAggressive;
  prm.urgency = 0;
  prm.cleanup = false;
  // touch model: the execution of the bid ahead of us at our price fills us
  auto r = run({add(2, 1, 'S', 1000, kAsk), add(3, 2, 'B', 100, kBid), exec(60, 2, 100)}, prm,
               {buy(100, 10, 1000)}, Config{0, 0, FillModel::kTouch});
  EXPECT_EQ(r.res().passive_shares, 100u);
  EXPECT_EQ(r.res().fill_notional, 100ull * kBid);
  EXPECT_EQ(r.res().quote_sum_passive, 100ull * (kBid + kAsk)) << "quoted before the execution";
  EXPECT_EQ(r.res().quote_sum_aggressive, 0u);
  EXPECT_EQ(r.res().end_bid, 0u) << "the only bid was executed";
  EXPECT_EQ(r.res().end_ask, kAsk);
}

// ---------------- TWAP ----------------
TEST(Twap, EqualSlicesOnSchedule) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kTwap;
  prm.twap_slices = 10;
  auto r = run(book(), prm, {buy(1000, 100, 1100)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 10u);
  for (size_t k = 0; k < sends.size(); ++k) {
    EXPECT_EQ(sends[k].time, 100 + 100 * k) << "slice " << k;
    EXPECT_EQ(sends[k].qty, 100u);
    EXPECT_EQ(sends[k].price, kAsk) << "IOC at the far touch";
  }
  EXPECT_EQ(r.res().filled, 1000u);
  EXPECT_EQ(r.res().filled_at_deadline, 1000u);
  EXPECT_EQ(r.res().aggressive_shares, 1000u);
  EXPECT_EQ(r.res().fill_notional, 1000ull * kAsk);
  EXPECT_EQ(r.res().status, Status::kDone);
}

TEST(Twap, ShortfallCarriesOverAndSkipsSharesAlreadyTaken) {
  // Top ask level has only 150 shares; the next level is a cent higher.
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kTwap;
  prm.twap_slices = 10;
  auto r = run({add(2, 1, 'S', 150, kAsk), add(3, 3, 'S', 10'000, kAsk + 100), add(4, 2, 'B', 1000, kBid)}, prm,
               {buy(1000, 100, 1100)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_GE(sends.size(), 3u);
  EXPECT_EQ(sends[1].price, kAsk) << "50 shares still available at the top level";
  EXPECT_EQ(sends[2].price, kAsk + 100) << "top level used up by us: next child goes to the next level";
  EXPECT_EQ(sends[2].qty, 150u) << "slice 3 target 300, filled 150";
  EXPECT_EQ(r.res().filled, 1000u);
  EXPECT_EQ(r.res().fill_notional, 150ull * kAsk + 850ull * (kAsk + 100));
}

TEST(Twap, AggressiveChildWalksUpToTakeBpsThroughTheTouch) {
  // Top ask has 30 shares; 5 bps through $100.00 is $100.05, so one child
  // takes 30 @ 100.00 and 70 @ 100.04, but nothing @ 100.06.
  Params prm;
  prm.kind = Kind::kTwap;
  prm.twap_slices = 1;
  prm.take_bps = 5;
  prm.cleanup = false;
  auto r = run({add(2, 1, 'S', 30, kAsk), add(3, 3, 'S', 70, kAsk + 400), add(4, 4, 'S', 500, kAsk + 600),
                add(5, 2, 'B', 100, kBid)},
               prm, {buy(200, 10, 1000)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 1u);
  EXPECT_EQ(sends[0].price, 1'000'500u);
  EXPECT_EQ(r.res().filled, 100u);
  EXPECT_EQ(r.res().fill_notional, 30ull * kAsk + 70ull * (kAsk + 400));
}

TEST(Twap, NothingSentWhileHalted) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kTwap;
  prm.twap_slices = 4;
  prm.cleanup = false;
  // Halted from 150 to 350: slices at 200 and 300 send nothing; slice at 400 catches up.
  auto r = run({add(2, 1, 'S', 100'000, kAsk), add(3, 2, 'B', 100, kBid), trading(150, 'H'), trading(350, 'T')},
               prm, {buy(400, 100, 500)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 2u);
  EXPECT_EQ(sends[0].time, 100u);
  EXPECT_EQ(sends[0].qty, 100u);
  EXPECT_EQ(sends[1].time, 400u);
  EXPECT_EQ(sends[1].qty, 300u);
  EXPECT_EQ(r.res().filled, 400u);
}

// ---------------- POV ----------------
TEST(Pov, TracksParticipationOfMarketVolume) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kPov;
  prm.pov_rate = 0.10;
  prm.check_ns = 100;
  prm.cleanup = false;
  // Market sells 900 at t=50 and 1,800 at t=250 (hitting the real bid).
  auto r = run({add(2, 1, 'S', 100'000, kAsk), add(3, 2, 'B', 100'000, kBid), exec(50, 2, 900), exec(250, 2, 1800)},
               prm, {buy(5000, 10, 1000)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 2u);
  EXPECT_EQ(sends[0].time, 110u);
  EXPECT_EQ(sends[0].qty, 100u) << "10% of all volume: 100 / (900 + 100)";
  EXPECT_EQ(sends[1].time, 310u);
  EXPECT_EQ(sends[1].qty, 200u) << "target 300 of 2,700 market shares";
  EXPECT_EQ(r.res().filled, 300u);
  EXPECT_EQ(r.res().vol_end - r.res().vol_start, 2700u);
}

TEST(Pov, NeverExceedsParentQuantity) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kPov;
  prm.pov_rate = 0.5;
  prm.check_ns = 100;
  prm.cleanup = false;
  auto r = run({add(2, 1, 'S', 100'000, kAsk), add(3, 2, 'B', 100'000, kBid), exec(50, 2, 10'000)}, prm,
               {buy(300, 10, 1000)});
  EXPECT_EQ(r.res().filled, 300u);
  uint64_t sent = 0;
  for (const auto& s : r.recs(AuditEvent::kNewSent)) sent += s.qty;
  EXPECT_EQ(sent, 300u);
}

// ---------------- passive-then-aggressive ----------------
TEST(PassiveAggressive, UrgencyZeroRestsUntilTheDeadlineThenSweeps) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kPassiveAggressive;
  prm.urgency = 0.0;
  prm.check_ns = 100;
  prm.cleanup_gap_ns = 100;
  auto r = run(book(), prm, {buy(1000, 10, 1000)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 2u);
  EXPECT_EQ(sends[0].time, 10u);
  EXPECT_EQ(sends[0].price, kBid) << "joins the near touch";
  EXPECT_EQ(sends[0].qty, 1000u);
  EXPECT_EQ(sends[1].time, 1100u) << "first cleanup try, one gap after the deadline";
  EXPECT_EQ(sends[1].price, 1'002'000u) << "20 bps through the far touch, on a whole cent";
  EXPECT_EQ(r.res().filled_at_deadline, 0u);
  EXPECT_EQ(r.res().filled, 1000u);
  EXPECT_EQ(r.res().aggressive_shares, 1000u);
  EXPECT_EQ(r.recs(AuditEvent::kCancelled).size(), 1u) << "the passive child was cancelled at the deadline";
}

TEST(PassiveAggressive, RepegsWhenTheTouchMoves) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kPassiveAggressive;
  prm.urgency = 0.0;
  prm.check_ns = 100;
  prm.cleanup = false;
  auto r = run({add(2, 1, 'S', 100'000, kAsk), add(3, 2, 'B', 500, kBid - 100), add(150, 3, 'B', 500, kBid)}, prm,
               {buy(1000, 10, 1000)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 2u);
  EXPECT_EQ(sends[0].price, kBid - 100);
  EXPECT_EQ(sends[1].price, kBid) << "re-pegged to the new best bid";
  EXPECT_EQ(sends[1].time, 210u) << "at the first check after the move, right after the cancel";
  EXPECT_EQ(sends[1].qty, 1000u);
}

TEST(PassiveAggressive, UrgencyOneCrossesTheScheduleDeficit) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kPassiveAggressive;
  prm.urgency = 1.0;
  prm.check_ns = 100;
  prm.cleanup_gap_ns = 100;
  auto r = run(book(), prm, {buy(1000, 10, 1010)});
  // At each check t = 110, 210, ..., 910 the schedule is ahead of fills by
  // 100 shares: the passive child is cancelled and 100 are crossed.
  uint64_t iocs_before_deadline = 0;
  for (const auto& s : r.recs(AuditEvent::kNewSent))
    if (s.price == kAsk && s.time < 1010) {
      ++iocs_before_deadline;
      EXPECT_EQ(s.qty, 100u) << "t=" << s.time;
    }
  EXPECT_EQ(iocs_before_deadline, 9u);
  EXPECT_EQ(r.res().filled_at_deadline, 900u);
  EXPECT_EQ(r.res().filled, 1000u);
}

// With latency comparable to the check interval, crossing orders are still in
// flight at the next check. They must count toward the schedule, or PA would
// cross the same deficit twice and run ahead of its own schedule.
TEST(PassiveAggressive, InFlightCrossesCountTowardTheSchedule) {
  // Second flow: the real bid disappears at t=50, so after the first cross there
  // is no near touch to re-post at and later crosses go out directly.
  const std::vector<Msg> with_bid = book();
  std::vector<Msg> no_bid = book();
  no_bid.push_back(del(50, 2));
  const std::vector<Msg>* const flows[] = {&with_bid, &no_bid};
  for (const std::vector<Msg>* flow : flows)
  for (uint64_t lat : {uint64_t{0}, uint64_t{60}, uint64_t{150}, uint64_t{250}}) {
    Params prm;
    prm.take_bps = 0;
    prm.kind = Kind::kPassiveAggressive;
    prm.urgency = 1.0;
    prm.check_ns = 100;
    prm.cleanup = false;
    auto r = run(*flow, prm, {buy(1000, 10, 1010)}, Config{lat, lat, FillModel::kQueue});
    uint64_t crossed = 0;
    for (const auto& s : r.recs(AuditEvent::kNewSent)) {
      if (s.price != kAsk) continue;  // aggressive children only
      crossed += s.qty;
      // schedule at the time of sending: 1000 * (t - 10) / 1000
      ASSERT_LE(crossed, s.time - 10) << "crossed ahead of the schedule at t=" << s.time << " lat=" << lat;
    }
    EXPECT_GT(crossed, 0u) << "lat=" << lat;
  }
}

TEST(PassiveAggressive, AdverseDriftCrossesTheDeficit) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kPassiveAggressive;
  prm.urgency = 0.0;  // would never cross on schedule alone
  prm.drift_bps = 10;
  prm.check_ns = 100;
  prm.cleanup = false;
  // At t=150 the market moves up 11 bps (mid 999,950 -> 1,001,050).
  auto r = run({add(2, 1, 'S', 100'000, kAsk), add(3, 2, 'B', 100'000, kBid), del(150, 1), del(151, 2),
                add(152, 3, 'S', 100'000, 1'001'100), add(153, 4, 'B', 100'000, 1'001'000)},
               prm, {buy(1000, 10, 1010)});
  bool crossed = false;
  for (const auto& s : r.recs(AuditEvent::kNewSent))
    if (s.price == 1'001'100u && s.time == 210u) { crossed = true; EXPECT_EQ(s.qty, 200u) << "deficit at 20%"; }
  EXPECT_TRUE(crossed);
}

TEST(PassiveAggressive, SellSideMirrors) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kPassiveAggressive;
  prm.urgency = 0.0;
  prm.check_ns = 100;
  prm.cleanup_gap_ns = 100;
  auto r = run(book(), prm, {sell(1000, 10, 1000)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 2u);
  EXPECT_EQ(sends[0].price, kAsk) << "a sell joins the best ask";
  // 99.99 * (1 - 0.0020) = 99.7900002 -> rounded up to a whole cent: never more than 20 bps through
  EXPECT_EQ(sends[1].price, 998'000u);
  EXPECT_EQ(r.res().filled, 1000u);
  EXPECT_EQ(r.oms->position(kLoc), -1000);
}

// ---------------- VWAP ----------------
namespace {
// cum at t = 0, 100, ..., 1000 ns
std::shared_ptr<const VolumeCurves> curve10() {
  auto c = std::make_shared<VolumeCurves>();
  (*c)["ALGO"] = VolumeCurve{0, 100, {0, .1, .1, .4, .5, .5, .6, .8, .9, 1.0, 1.0}};
  return c;
}
}  // namespace

TEST(Vwap, CurveIsLinearWithinABinAndFlatOutside) {
  const VolumeCurve c{1000, 100, {0, .2, .2, 1.0}};
  EXPECT_DOUBLE_EQ(c.at(0), 0.0);
  EXPECT_DOUBLE_EQ(c.at(1000), 0.0);
  EXPECT_DOUBLE_EQ(c.at(1050), 0.1);
  EXPECT_DOUBLE_EQ(c.at(1100), 0.2);
  EXPECT_DOUBLE_EQ(c.at(1150), 0.2);
  EXPECT_DOUBLE_EQ(c.at(1275), 0.8);
  EXPECT_DOUBLE_EQ(c.at(1300), 1.0);
  EXPECT_DOUBLE_EQ(c.at(99999), 1.0);
  EXPECT_THROW(VolumeCurve{}.at(5), std::logic_error);
}

TEST(Vwap, TargetFollowsTheCurveOverTheWindow) {
  Params prm;
  prm.kind = Kind::kVwap;
  prm.take_bps = 0;
  prm.check_ns = 100;
  prm.cleanup = false;
  prm.curves = curve10();
  // window [100, 900]: F(100) = 0.1, F(900) = 1.0, target = 1000 * (F(t) - 0.1) / 0.9
  auto r = run(book(), prm, {buy(1000, 100, 900)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  // at each check, the target through the next check (capped at the deadline)
  const std::vector<std::pair<uint64_t, uint32_t>> want = {{200, 333}, {300, 111}, {500, 111},
                                                            {600, 222}, {700, 111}, {800, 112}};
  ASSERT_EQ(sends.size(), want.size());
  for (size_t k = 0; k < want.size(); ++k) {
    EXPECT_EQ(sends[k].time, want[k].first) << "send " << k;
    EXPECT_EQ(sends[k].qty, want[k].second) << "send " << k;
    EXPECT_EQ(sends[k].price, kAsk);
  }
  EXPECT_EQ(r.res().filled, 1000u) << "the last check (800) targets F(900) = 1: all of it before the deadline";
  EXPECT_EQ(r.res().filled_at_deadline, 1000u);
}

TEST(Vwap, ChildrenInFlightCountTowardTheTarget) {
  // 150 ns each way, checks every 100 ns: each IOC is still travelling at the
  // next check, so only the increase in the target may be sent.
  Params prm;
  prm.kind = Kind::kVwap;
  prm.take_bps = 0;
  prm.check_ns = 100;
  prm.cleanup = false;
  prm.curves = curve10();
  auto r = run(book(), prm, {buy(1000, 100, 900)}, Config{150, 150, FillModel::kQueue});
  const auto sends = r.recs(AuditEvent::kNewSent);
  // at each check, the target through the next check (capped at the deadline)
  const std::vector<std::pair<uint64_t, uint32_t>> want = {{200, 333}, {300, 111}, {500, 111},
                                                            {600, 222}, {700, 111}, {800, 112}};
  ASSERT_EQ(sends.size(), want.size());
  for (size_t k = 0; k < want.size(); ++k) {
    EXPECT_EQ(sends[k].time, want[k].first) << "send " << k;
    EXPECT_EQ(sends[k].qty, want[k].second) << "send " << k;
  }
  EXPECT_EQ(r.res().filled, 1000u);
}

TEST(Vwap, InterpolatesBetweenBinEdgesAndSellsMirror) {
  Params prm;
  prm.kind = Kind::kVwap;
  prm.take_bps = 0;
  prm.check_ns = 50;
  prm.cleanup = false;
  prm.curves = curve10();
  // window [250, 450]: F(250) = 0.25, F(450) = 0.5. Check at 250 targets F(300) = 0.4: (0.4 - 0.25) / 0.25 = 0.6;
  // at 300, F(350) = 0.45: 0.8; at 350, F(400) = 0.5: 1.0; at 400, F(450) = 0.5: nothing more
  auto r = run(book(), prm, {sell(100, 250, 450)});
  const auto sends = r.recs(AuditEvent::kNewSent);
  ASSERT_EQ(sends.size(), 3u);
  EXPECT_EQ(sends[0].time, 250u);  EXPECT_EQ(sends[0].qty, 60u);
  EXPECT_EQ(sends[1].time, 300u);  EXPECT_EQ(sends[1].qty, 20u);
  EXPECT_EQ(sends[2].time, 350u);  EXPECT_EQ(sends[2].qty, 20u);
  EXPECT_EQ(sends[0].side, 1) << "sell";
  EXPECT_EQ(sends[0].price, kBid) << "IOC at the far touch (the bid)";
  EXPECT_EQ(r.res().filled, 100u);
}

TEST(Vwap, SkipsWithoutACurveOrWhenTheWindowHasNoVolume) {
  Params prm;
  prm.kind = Kind::kVwap;
  auto r0 = run(book(), prm, {buy(100, 10, 100)});
  EXPECT_EQ(r0.res().status, Status::kSkipped);
  EXPECT_EQ(r0.res().skip_reason, "no volume curve");
  prm.curves = curve10();
  auto r1 = run(book(), prm, {buy(100, 110, 190)});  // F flat at 0.1 over [100, 200]
  EXPECT_EQ(r1.res().status, Status::kSkipped);
  EXPECT_EQ(r1.res().skip_reason, "volume curve flat over the window");
  EXPECT_EQ(r1.oms->stats().sent, 0u);
}

// ---------------- common ----------------
TEST(Algo, WindowSnapshotRunsToTheDeadlineEvenAfterEarlyCompletion) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  prm.kind = Kind::kTwap;
  prm.twap_slices = 1;  // buys everything at the start
  auto r = run({add(2, 1, 'S', 100'000, kAsk), add(3, 2, 'B', 100'000, kBid), exec(500, 2, 500), exec(1500, 2, 700)},
               prm, {buy(100, 10, 1000)});
  EXPECT_EQ(r.res().filled, 100u);
  EXPECT_EQ(r.res().vol_end - r.res().vol_start, 500u) << "only the execution inside [start, end]";
  EXPECT_EQ(r.res().notional_end - r.res().notional_start, 500ull * kBid);
}

TEST(Algo, SkipsUnknownSymbolsAndOneSidedBooks) {
  Params prm;
  prm.take_bps = 0;  // children at the far touch exactly
  auto r = run({add(2, 1, 'S', 100, kAsk)}, prm,
               {Parent{1, "NOPE", Side::kBid, 100, 10, 100}, Parent{2, "ALGO", Side::kBid, 100, 10, 100}});
  EXPECT_EQ(r.res(0).status, Status::kSkipped);
  EXPECT_EQ(r.res(0).skip_reason, "unknown symbol");
  EXPECT_EQ(r.res(1).status, Status::kSkipped);
  EXPECT_EQ(r.res(1).skip_reason, "no two-sided quote at arrival");
  EXPECT_EQ(r.oms->stats().sent, 0u);
}

TEST(Algo, RejectsDuplicateOrZeroParentIds) {
  Params prm;
  EXPECT_THROW(Runner(prm, {buy(100, 10, 100), buy(100, 200, 300)}), std::invalid_argument);
  EXPECT_THROW(Runner(prm, {Parent{0, "ALGO", Side::kBid, 100, 10, 100}}), std::invalid_argument);
}

// ---------------- property test ----------------
namespace {

std::vector<Msg> random_flow(uint64_t seed, int n, uint64_t& end_ts) {
  std::mt19937_64 rng(seed);
  std::vector<Msg> out;
  std::map<uint64_t, std::pair<char, uint32_t>> live;
  uint64_t ts = 2, next = 1;
  char st = 'T';
  for (int i = 0; i < n; ++i) {
    const int op = static_cast<int>(rng() % 100);
    if (op < 1) {
      st = st == 'T' ? 'H' : 'T';
      out.push_back(trading(ts, st));
    } else if (op < 50 || live.size() < 4) {
      const bool bid = rng() % 2;
      // bids 99.95-99.99, asks 100.00-100.04: never crossing the real book
      const uint32_t px = bid ? kBid - 100 * static_cast<uint32_t>(rng() % 5) : kAsk + 100 * static_cast<uint32_t>(rng() % 5);
      const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 300);
      out.push_back(add(ts, next, bid ? 'B' : 'S', sh, px));
      live[next++] = {bid ? 'B' : 'S', sh};
    } else {
      auto it = live.begin();
      std::advance(it, static_cast<long>(rng() % live.size()));
      if (op < 80) {
        const uint32_t q = 1 + static_cast<uint32_t>(rng() % it->second.second);
        out.push_back(exec(ts, it->first, q));
        if ((it->second.second -= q) == 0) live.erase(it);
      } else {
        out.push_back(del(ts, it->first));
        live.erase(it);
      }
    }
    ts += 2 * (1 + rng() % 5);
  }
  end_ts = ts;
  return out;
}

}  // namespace

TEST(Algo, PropertyNeverOvercommittedAndLogAttributesEveryFill) {
  uint64_t runs = 0, fills = 0, children = 0, completed = 0, vwap_filled_parents = 0;
  for (uint64_t seed = 1; seed <= 12; ++seed) {
    uint64_t end_ts = 0;
    const auto flow = random_flow(seed, 4000, end_ts);
    std::mt19937_64 rng(seed * 101);
    // Non-overlapping parents in the one symbol, alternating sides.
    std::vector<Parent> parents;
    uint64_t t = 20;
    for (uint32_t id = 1; t + 200 < end_ts; ++id) {
      const uint64_t dur = 200 + rng() % 4000;
      const uint64_t start = t, end = std::min(end_ts, t + dur);
      parents.push_back(Parent{id, "ALGO", rng() % 2 ? Side::kBid : Side::kAsk, 1 + static_cast<uint32_t>(rng() % 2000),
                               start, end});
      t = end + 500 + rng() % 500;  // gap > cleanup window: no overlap of children
    }
    // a random volume curve over the flow (some flat bins) for VWAP
    auto curves = std::make_shared<VolumeCurves>();
    {
      VolumeCurve c{0, 1 + end_ts / 40, {0.0}};
      std::vector<double> w(40);
      double tot = 0;
      for (double& x : w) tot += (x = rng() % 3 == 0 ? 0.0 : static_cast<double>(rng() % 100));
      double acc = 0;
      for (double x : w) c.cum.push_back((acc += x) / tot);
      c.cum.back() = 1.0;
      (*curves)["ALGO"] = c;
    }
    for (Kind kind : {Kind::kTwap, Kind::kPov, Kind::kPassiveAggressive, Kind::kVwap})
      for (FillModel model : {FillModel::kQueue, FillModel::kTradeThrough, FillModel::kTouch})
        for (uint64_t lat : {uint64_t{0}, uint64_t{6}}) {
          Params prm;
          prm.kind = kind;
          prm.twap_slices = 1 + static_cast<uint32_t>(rng() % 20);
          prm.pov_rate = 0.05 + 0.3 * static_cast<double>(rng() % 100) / 100.0;
          prm.check_ns = 10 + rng() % 100;
          prm.urgency = static_cast<double>(rng() % 101) / 100.0;
          prm.drift_bps = static_cast<double>(rng() % 20);
          prm.take_bps = static_cast<double>(rng() % 3) * 5.0;
          prm.cleanup = rng() % 4 != 0;
          prm.cleanup_tries = 1 + static_cast<uint32_t>(rng() % 5);
          prm.cleanup_gap_ns = 20 + rng() % 60;
          prm.curves = curves;
          RiskLimits lim;
          lim.max_position = 1'000'000;
          auto r = run(flow, prm, parents, Config{lat, lat, model}, lim);
          auto again = run(flow, prm, parents, Config{lat, lat, model}, lim);
          ++runs;
          const auto& recs = r.oms->log().records();
          ASSERT_EQ(recs.size(), again.oms->log().records().size()) << "determinism";
          ASSERT_EQ(std::memcmp(recs.data(), again.oms->log().records().data(), recs.size() * sizeof(AuditRecord)), 0)
              << "determinism";
          // Walk the log: per parent, filled + open never exceeds qty at any send.
          std::map<uint64_t, uint64_t> filled, child_open, child_parent;
          std::map<uint64_t, int64_t> open_by_parent;
          const uint64_t cleanup_window = prm.cleanup ? uint64_t{prm.cleanup_tries} * prm.cleanup_gap_ns : 0;
          for (const auto& rec : recs) {
            const auto e = static_cast<AuditEvent>(rec.event);
            if (e == AuditEvent::kRiskReject) continue;
            const Parent& p = parents.at(rec.tag - 1);
            ASSERT_EQ(p.id, rec.tag);
            if (e == AuditEvent::kNewSent) {
              ASSERT_EQ(rec.side, p.side == Side::kBid ? 0 : 1) << "child on the wrong side";
              ASSERT_GE(rec.time, p.start_ns);
              ASSERT_LE(rec.time, p.end_ns + cleanup_window) << "child after the parent's window";
              ASSERT_LE(filled[p.id] + static_cast<uint64_t>(open_by_parent[p.id]) + rec.qty, p.qty)
                  << "over-committed parent " << p.id << " seed " << seed;
              child_open[rec.order_id] = rec.qty;
              open_by_parent[p.id] += rec.qty;
              ++children;
            } else if (child_open.count(rec.order_id)) {
              // leaves = open qty after the event (0 once terminal)
              const uint64_t before = child_open[rec.order_id];
              const uint64_t after = rec.leaves;
              open_by_parent[p.id] -= static_cast<int64_t>(before) - static_cast<int64_t>(after);
              child_open[rec.order_id] = after;
              if (e == AuditEvent::kFill) { filled[p.id] += rec.qty; ++fills; }
            }
          }
          for (size_t i = 0; i < parents.size(); ++i) {
            const ParentResult& pr = r.res(i);
            ASSERT_LE(pr.filled, pr.p.qty);
            ASSERT_EQ(pr.filled, filled[pr.p.id]) << "the log attributes every fill to its parent";
            ASSERT_EQ(pr.filled, pr.passive_shares + pr.aggressive_shares);
            ASSERT_LE(pr.filled_at_deadline, pr.filled);
            ASSERT_NE(pr.status, Status::kActive);
            ASSERT_NE(pr.status, Status::kPending);
            if (pr.status != Status::kSkipped) ASSERT_GE(pr.vol_end, pr.vol_start);
            if (pr.filled == pr.p.qty) ++completed;
            if (kind == Kind::kVwap && pr.filled > 0) ++vwap_filled_parents;
          }
          ASSERT_EQ(r.oms->open_orders(), 0u) << "every child is closed by the end";
        }
  }
  std::printf("algo property totals: runs=%llu children=%llu fills=%llu completed_parents=%llu\n",
              (unsigned long long)runs, (unsigned long long)children, (unsigned long long)fills,
              (unsigned long long)completed);
  EXPECT_EQ(runs, 12u * 4 * 3 * 2);
  EXPECT_GT(vwap_filled_parents, 100u) << "VWAP parents trade in the property test, not just get skipped";
  std::printf("vwap parents with fills: %llu\n", (unsigned long long)vwap_filled_parents);
  EXPECT_GT(fills, 5000u);
  EXPECT_GT(children, 5000u);
}
