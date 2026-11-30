// Matching engine tests: each documented rule, then a property test that the
// engine and the naive reference matcher emit IDENTICAL report sequences on
// random order streams, with invariants checked after every operation.
#include <gtest/gtest.h>

#include <random>
#include <vector>

#include "lob/match/engine.hpp"
#include "naive_matcher.hpp"

using namespace lob::match;

namespace {
struct Rec {
  std::vector<Report> r;
  void operator()(const Report& x) { r.push_back(x); }
};
NewOrder L(uint64_t id, Side s, uint32_t px, uint32_t q, uint32_t owner = 0) {
  return {id, owner, s, OrdType::kLimit, px, q};
}
constexpr Side B = Side::kBid, S = Side::kAsk;
}  // namespace

TEST(Match, RestsWhenNotMarketable) {
  Engine e; Rec out;
  e.submit(L(1, B, 100, 10), out);
  e.submit(L(2, S, 101, 5), out);
  ASSERT_EQ(out.r.size(), 2u);
  EXPECT_EQ(out.r[0].type, ExecType::kAck);
  EXPECT_EQ(e.best_bid(), 100u); EXPECT_EQ(e.best_ask(), 101u);
  EXPECT_EQ(e.resting(), 2u);
  EXPECT_TRUE(e.check_invariants());
}

TEST(Match, TradesAtRestingPriceInPriceTimeOrder) {
  Engine e; Rec out;
  e.submit(L(1, S, 101, 5), out);
  e.submit(L(2, S, 100, 5), out);   // better price, later
  e.submit(L(3, S, 100, 5), out);   // same price, later than 2
  out.r.clear();
  e.submit(L(9, B, 105, 12), out);  // sweeps 100 (2 then 3) then 2 of 101
  // Ack, then fill pairs: (2,9)@100x5, (3,9)@100x5, (1,9)@101x2
  ASSERT_EQ(out.r.size(), 7u);
  EXPECT_EQ(out.r[1].order_id, 2u); EXPECT_EQ(out.r[1].price, 100u); EXPECT_EQ(out.r[1].qty, 5u);
  EXPECT_EQ(out.r[3].order_id, 3u);
  EXPECT_EQ(out.r[5].order_id, 1u); EXPECT_EQ(out.r[5].price, 101u); EXPECT_EQ(out.r[5].qty, 2u);
  EXPECT_EQ(out.r[5].leaves, 3u);   // resting order 1 has 3 left
  EXPECT_EQ(out.r[6].leaves, 0u);   // aggressor fully filled, does not rest
  EXPECT_EQ(e.leaves(1), 3u);
  EXPECT_FALSE(e.has_bid());
  EXPECT_TRUE(e.check_invariants());
}

TEST(Match, LimitRemainderRestsIocAndMarketDoNot) {
  Engine e; Rec out;
  e.submit(L(1, S, 100, 5), out);
  e.submit(L(2, B, 100, 8), out);   // 5 trade, 3 rest at 100
  EXPECT_EQ(e.best_bid(), 100u); EXPECT_EQ(e.leaves(2), 3u);
  e.submit(L(3, S, 99, 1), out);    // hits bid 2
  out.r.clear();
  e.submit({4, 0, S, OrdType::kIOC, 100, 10}, out);  // 2 trade, 8 cancelled
  EXPECT_EQ(out.r.back().type, ExecType::kCancelled);
  EXPECT_EQ(out.r.back().reason, Reason::kIOCRemainder);
  EXPECT_EQ(out.r.back().qty, 8u);
  EXPECT_FALSE(e.has_bid()); EXPECT_FALSE(e.has_ask());
  out.r.clear();
  e.submit({5, 0, B, OrdType::kMarket, 0, 3}, out);  // empty book: all cancelled
  EXPECT_EQ(out.r.back().reason, Reason::kMarketRemainder);
  EXPECT_EQ(e.resting(), 0u);
}

TEST(Match, MarketOrderIgnoresPrice) {
  Engine e; Rec out;
  e.submit(L(1, S, 500, 2), out);
  e.submit(L(2, S, 900, 2), out);
  out.r.clear();
  e.submit({3, 0, B, OrdType::kMarket, 0, 4}, out);
  // Ack, fill pair at 500 (indices 1-2), fill pair at 900 (indices 3-4)
  ASSERT_EQ(out.r.size(), 5u);
  EXPECT_EQ(out.r[1].price, 500u);
  EXPECT_EQ(out.r[3].price, 900u);
  EXPECT_EQ(out.r[4].leaves, 0u);
  EXPECT_FALSE(e.has_ask());
}

TEST(Match, SelfMatchCancelsIncomingRemainder) {
  Engine e; Rec out;
  e.submit(L(1, S, 100, 5, /*owner*/ 7), out);
  e.submit(L(2, S, 101, 5, 8), out);
  out.r.clear();
  e.submit(L(3, B, 101, 10, 7), out);  // best contra is own order: cancel incoming
  ASSERT_EQ(out.r.size(), 2u);
  EXPECT_EQ(out.r[1].type, ExecType::kCancelled);
  EXPECT_EQ(out.r[1].reason, Reason::kSelfMatch);
  EXPECT_EQ(e.leaves(1), 5u);  // resting own order untouched
  out.r.clear();
  e.submit(L(4, B, 101, 3, 0), out);  // owner 0: no self-match prevention
  EXPECT_EQ(out.r[1].type, ExecType::kFill);
}

TEST(Match, ReplaceSizeDownKeepsPriorityOtherwiseLoses) {
  Engine e; Rec out;
  e.submit(L(1, B, 100, 10), out);
  e.submit(L(2, B, 100, 10), out);
  e.replace(1, 100, 4, out);  // size down, same price: stays first
  EXPECT_EQ(e.queue(B, 100), (std::vector<uint64_t>{1, 2}));
  e.replace(1, 100, 9, out);  // size up: goes to back
  EXPECT_EQ(e.queue(B, 100), (std::vector<uint64_t>{2, 1}));
  e.replace(2, 101, 10, out);  // price change: new level
  EXPECT_EQ(e.best_bid(), 101u);
  e.submit(L(3, S, 102, 5), out);
  out.r.clear();
  e.replace(3, 101, 5, out);   // replace into a marketable price trades immediately
  EXPECT_EQ(out.r[1].type, ExecType::kFill);
  EXPECT_EQ(e.leaves(2), 5u);
  EXPECT_TRUE(e.check_invariants());
}

TEST(Match, QueriesTrackRestingState) {
  Engine e; Rec out;
  e.submit(L(1, B, 100, 10), out);
  EXPECT_EQ(e.price_of(1), 100u); EXPECT_EQ(e.leaves(1), 10u);
  e.replace(1, 102, 4, out);
  EXPECT_EQ(e.price_of(1), 102u); EXPECT_EQ(e.leaves(1), 4u);
  e.submit(L(2, S, 102, 4), out);  // fills order 1 completely
  EXPECT_EQ(e.price_of(1), 0u); EXPECT_EQ(e.leaves(1), 0u);
  EXPECT_EQ(e.price_of(2), 0u);  // aggressor fully filled, never rested
  EXPECT_EQ(e.price_of(99), 0u);
}

TEST(Match, Rejects) {
  Engine e; Rec out;
  e.submit(L(1, B, 100, 0), out);
  e.submit(L(2, B, 0, 5), out);
  e.submit(L(3, B, 100, 5), out);
  e.submit(L(3, B, 100, 5), out);
  e.cancel(99, out);
  e.replace(98, 100, 1, out);
  std::vector<Reason> want = {Reason::kZeroQty, Reason::kBadPrice, Reason::kNone,
                              Reason::kDuplicateId, Reason::kUnknownId, Reason::kUnknownId};
  ASSERT_EQ(out.r.size(), want.size());
  for (size_t i = 0; i < want.size(); ++i) EXPECT_EQ(out.r[i].reason, want[i]) << i;
  e.cancel(3, out);
  EXPECT_EQ(out.r.back().type, ExecType::kCancelled);
  EXPECT_EQ(out.r.back().qty, 5u);
  e.cancel(3, out);  // already gone
  EXPECT_EQ(out.r.back().reason, Reason::kUnknownId);
}

// Property test: identical report streams vs the naive O(n) matcher.
TEST(Match, RandomStreamsMatchNaiveReference) {
  for (uint64_t seed = 1; seed <= 40; ++seed) {
    std::mt19937_64 rng(seed);
    Engine e(64);  // small capacity hint: exercises index growth
    testutil::NaiveMatcher n;
    Rec out;
    std::vector<uint64_t> ids;
    uint64_t next = 1;
    for (int step = 0; step < 4000; ++step) {
      const int op = static_cast<int>(rng() % 20);
      const Side side = rng() % 2 ? B : S;
      const uint32_t px = 95 + static_cast<uint32_t>(rng() % 11);
      const uint32_t q = static_cast<uint32_t>(rng() % 20);  // 0 sometimes: reject path
      const uint32_t owner = static_cast<uint32_t>(rng() % 4);  // 0 = no STP
      if (op < 11 || ids.empty()) {
        const OrdType t = op < 8 ? OrdType::kLimit : (op < 10 ? OrdType::kIOC : OrdType::kMarket);
        // occasionally reuse an id (duplicate if still resting) or send price 0
        const uint64_t id = (rng() % 25 == 0 && !ids.empty()) ? ids[rng() % ids.size()] : next++;
        const uint32_t p = rng() % 40 == 0 ? 0 : px;
        NewOrder o{id, owner, side, t, p, q};
        e.submit(o, out);
        n.submit(o);
        ids.push_back(id);
      } else if (op < 15) {
        const uint64_t id = ids[rng() % ids.size()];
        e.cancel(id, out);
        n.cancel(id);
      } else {
        const uint64_t id = ids[rng() % ids.size()];
        const uint32_t p = rng() % 40 == 0 ? 0 : px;
        e.replace(id, p, q, out);
        n.replace(id, p, q);
      }
      ASSERT_EQ(out.r.size(), n.out.size()) << "seed " << seed << " step " << step;
      ASSERT_EQ(out.r.back(), n.out.back()) << "seed " << seed << " step " << step;
      ASSERT_TRUE(e.check_invariants()) << "seed " << seed << " step " << step;
      ASSERT_EQ(e.resting(), n.rest.size());
      ASSERT_EQ(e.has_bid() ? std::optional<uint32_t>(e.best_bid()) : std::nullopt, n.best(B));
      ASSERT_EQ(e.has_ask() ? std::optional<uint32_t>(e.best_ask()) : std::nullopt, n.best(S));
    }
    ASSERT_EQ(out.r, n.out) << "seed " << seed;
  }
}
