// OFI (M5): the Cont-Kukanov-Stoikov event formula on each kind of best-quote
// change, and the per-second grid's bucketing, state sampling and depth
// time-weighting at second boundaries.
#include <gtest/gtest.h>

#include "lob/research/ofi.hpp"

using lob::research::Grid;
using lob::research::ofi_event;
using lob::research::Quote;

namespace {
Quote q(uint32_t b, uint64_t bs, uint32_t a, uint64_t as) { return Quote{b, a, bs, as}; }
constexpr uint64_t S = Grid::kSec;
}  // namespace

TEST(Ofi, EventFormulaOnEachKindOfChange) {
  const Quote p = q(100, 10, 102, 10);
  EXPECT_EQ(ofi_event(p, q(100, 15, 102, 10)), 5) << "bid size up at the same price: +dq";
  EXPECT_EQ(ofi_event(p, q(100, 4, 102, 10)), -6) << "bid size down at the same price";
  EXPECT_EQ(ofi_event(p, q(101, 7, 102, 10)), 7) << "better bid: + its size";
  EXPECT_EQ(ofi_event(p, q(99, 20, 102, 10)), -10) << "bid level gone: - the old size";
  EXPECT_EQ(ofi_event(p, q(100, 10, 102, 4)), 6) << "ask size down: buying pressure";
  EXPECT_EQ(ofi_event(p, q(100, 10, 101, 3)), -3) << "better ask: - its size";
  EXPECT_EQ(ofi_event(p, q(100, 10, 103, 8)), 10) << "ask level gone: + the old size";
  EXPECT_EQ(ofi_event(p, p), 0);
}

TEST(Ofi, GridBucketsStatesAndDepth) {
  Grid g(10, 13);  // seconds 10..13
  const Quote a = q(100, 10, 102, 30), b = q(100, 20, 102, 30), c = q(101, 5, 102, 30);
  g.on_quote(8 * S + 500'000'000, a);   // before row 10's (9,10]: sets the state, no bucket
  g.on_quote(10 * S, b);                // exactly at 10 s: in bucket 10, and in the state at 10
  g.on_quote(11 * S + 250'000'000, c);  // in bucket 12; state at 11 is still b
  g.on_quote(11 * S + 600'000'000, c);  // no change: no event
  g.finish();
  const auto& r = g.rows();
  ASSERT_EQ(r.size(), 4u);
  EXPECT_EQ(r[0].events, 1u);  EXPECT_EQ(r[0].ofi, 10);  // a -> b: +20 - 10
  EXPECT_TRUE(r[0].q == b);
  EXPECT_EQ(r[1].events, 0u);  EXPECT_TRUE(r[1].q == b);
  EXPECT_EQ(r[2].events, 1u);  EXPECT_EQ(r[2].ofi, 5);   // b -> c: better bid, +5
  EXPECT_TRUE(r[2].q == c);
  EXPECT_TRUE(r[3].q == c) << "carried forward to the end";
  // row 10 is (9,10]: quote a (depth 20) the whole second; b arrives at exactly 10 s
  EXPECT_EQ(r[0].valid_ns, S);
  EXPECT_DOUBLE_EQ(r[0].depth_ns, 20.0 * 1e9);
  // (11,12]: b (25) for 0.25 s, then c (17.5) for 0.75 s
  EXPECT_EQ(r[2].valid_ns, S);
  EXPECT_DOUBLE_EQ(r[2].depth_ns, 25.0 * 2.5e8 + 17.5 * 7.5e8);
  EXPECT_DOUBLE_EQ(r[3].depth_ns, 17.5 * 1e9);
  // spread: a and b are 2 wide, c is 1 wide
  EXPECT_DOUBLE_EQ(r[0].spread_ns, 2.0 * 1e9);
  EXPECT_DOUBLE_EQ(r[2].spread_ns, 2.0 * 2.5e8 + 1.0 * 7.5e8);
  EXPECT_DOUBLE_EQ(r[3].spread_ns, 1.0 * 1e9);
}

TEST(Ofi, InvalidQuotesCountButAddNothing) {
  Grid g(1, 2);
  g.on_quote(S / 2, q(100, 10, 102, 10));            // from empty: invalid before
  g.on_quote(S / 2 + 1, q(102, 10, 102, 10));        // locked: invalid after
  g.on_quote(S / 2 + 2, q(100, 10, 102, 10));        // from locked: invalid before
  g.on_quote(S / 2 + 3, q(100, 12, 102, 10));        // valid: +2
  g.finish();
  EXPECT_EQ(g.rows()[0].events, 4u);
  EXPECT_EQ(g.rows()[0].invalid, 3u);
  EXPECT_EQ(g.rows()[0].ofi, 2);
  EXPECT_EQ(g.rows()[0].valid_ns, S / 2 - 1u) << "the locked nanosecond is not valid time";
  EXPECT_DOUBLE_EQ(g.rows()[0].spread_ns, 2.0 * (S / 2 - 1)) << "no spread credited while locked";
}
