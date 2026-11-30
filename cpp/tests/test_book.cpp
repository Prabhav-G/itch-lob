// Order book semantics tests. Messages are built as real ITCH wire bytes and
// fed through the parser, so the tests cover parser -> book end to end.
#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "itch_builder.hpp"
#include "lob/book/order_book.hpp"
#include "lob/itch/parser.hpp"

using lob::book::OrderBook;
using lob::book::Side;

namespace {

constexpr uint16_t kLoc = 7;
uint64_t g_ts = 1;

Msg add(uint64_t ref, char side, uint32_t shares, uint32_t price, uint16_t loc = kLoc) {
  return Msg('A', 36).hdr(loc, 0, g_ts++).be(11, 8, ref).str(19, std::string(1, side))
      .be(20, 4, shares).str(24, "TEST    ").be(32, 4, price);
}
Msg add_mpid(uint64_t ref, char side, uint32_t shares, uint32_t price) {
  return Msg('F', 40).hdr(kLoc, 0, g_ts++).be(11, 8, ref).str(19, std::string(1, side))
      .be(20, 4, shares).str(24, "TEST    ").be(32, 4, price).str(36, "ABCD");
}
Msg exec(uint64_t ref, uint32_t shares, uint16_t loc = kLoc) {
  return Msg('E', 31).hdr(loc, 0, g_ts++).be(11, 8, ref).be(19, 4, shares).be(23, 8, 1);
}
Msg exec_px(uint64_t ref, uint32_t shares, uint32_t px) {
  return Msg('C', 36).hdr(kLoc, 0, g_ts++).be(11, 8, ref).be(19, 4, shares).be(23, 8, 1)
      .str(31, "Y").be(32, 4, px);
}
Msg cancel(uint64_t ref, uint32_t shares) {
  return Msg('X', 23).hdr(kLoc, 0, g_ts++).be(11, 8, ref).be(19, 4, shares);
}
Msg del(uint64_t ref) { return Msg('D', 19).hdr(kLoc, 0, g_ts++).be(11, 8, ref); }
Msg replace(uint64_t old_ref, uint64_t new_ref, uint32_t shares, uint32_t price) {
  return Msg('U', 35).hdr(kLoc, 0, g_ts++).be(11, 8, old_ref).be(19, 8, new_ref)
      .be(27, 4, shares).be(31, 4, price);
}

void feed(OrderBook& b, std::initializer_list<Msg> ms) {
  auto buf = cat(ms);
  auto r = lob::itch::parse(buf.data(), buf.size(), b);
  ASSERT_EQ(r.status, lob::itch::ParseStatus::kOk);
}

std::vector<uint64_t> fifo(const OrderBook& b, Side s, uint32_t px) {
  const auto& bk = b.book(kLoc);
  const auto& lvl = s == Side::kBid ? bk.bids.at(px) : bk.asks.at(px);
  return {lvl.fifo.begin(), lvl.fifo.end()};
}

}  // namespace

TEST(Book, AddBuildsLevelsAndBest) {
  OrderBook b;
  feed(b, {add(1, 'B', 100, 1000), add(2, 'B', 50, 1001), add(3, 'S', 70, 1005),
           add(4, 'S', 30, 1003), add_mpid(5, 'B', 10, 1001)});
  const auto& bk = b.book(kLoc);
  EXPECT_EQ(bk.best_bid(), 1001u);
  EXPECT_EQ(bk.best_ask(), 1003u);
  EXPECT_EQ(bk.bids.at(1001).shares, 60u);
  EXPECT_EQ(bk.bids.at(1001).orders, 2u);
  EXPECT_EQ(bk.bids.size(), 2u);
  EXPECT_EQ(bk.asks.size(), 2u);
  EXPECT_EQ(b.live_orders(), 5u);
  EXPECT_EQ(b.errors().any(), 0u);
  EXPECT_TRUE(b.check_invariants());
}

TEST(Book, FifoIsTimePriority) {
  OrderBook b;
  feed(b, {add(1, 'B', 100, 1000), add(2, 'B', 100, 1000), add(3, 'B', 100, 1000)});
  EXPECT_EQ(fifo(b, Side::kBid, 1000), (std::vector<uint64_t>{1, 2, 3}));
  feed(b, {del(2)});
  EXPECT_EQ(fifo(b, Side::kBid, 1000), (std::vector<uint64_t>{1, 3}));
  EXPECT_TRUE(b.check_invariants());
}

TEST(Book, PartialAndFullExecution) {
  OrderBook b;
  feed(b, {add(1, 'S', 100, 2000), add(2, 'S', 40, 2000), exec(1, 30)});
  EXPECT_EQ(b.find(1)->shares, 70u);
  EXPECT_EQ(b.book(kLoc).asks.at(2000).shares, 110u);
  feed(b, {exec(1, 70)});  // exact remainder removes the order
  EXPECT_EQ(b.find(1), nullptr);
  EXPECT_EQ(fifo(b, Side::kAsk, 2000), (std::vector<uint64_t>{2}));
  feed(b, {exec_px(2, 40, 1999)});  // C: shares come off the resting order
  EXPECT_TRUE(b.book(kLoc).asks.empty());
  EXPECT_EQ(b.counters().executed_shares, 140u);
  EXPECT_EQ(b.errors().any(), 0u);
  EXPECT_TRUE(b.check_invariants());
}

TEST(Book, CancelPartialThenFull) {
  OrderBook b;
  feed(b, {add(1, 'B', 100, 500), cancel(1, 25)});
  EXPECT_EQ(b.find(1)->shares, 75u);
  feed(b, {cancel(1, 75)});
  EXPECT_EQ(b.find(1), nullptr);
  EXPECT_TRUE(b.book(kLoc).bids.empty());
  EXPECT_EQ(b.errors().any(), 0u);
}

TEST(Book, DeleteAfterPartialExecution) {
  OrderBook b;
  feed(b, {add(1, 'B', 100, 500), exec(1, 60), del(1)});
  EXPECT_EQ(b.live_orders(), 0u);
  EXPECT_TRUE(b.book(kLoc).bids.empty());
  EXPECT_EQ(b.errors().any(), 0u);
}

TEST(Book, ReplaceMovesAndLosesPriority) {
  OrderBook b;
  feed(b, {add(1, 'S', 100, 900), add(2, 'S', 100, 900), add(3, 'S', 100, 901)});
  feed(b, {replace(1, 11, 80, 901)});  // to a different price: back of that queue
  EXPECT_EQ(b.find(1), nullptr);
  ASSERT_NE(b.find(11), nullptr);
  EXPECT_EQ(b.find(11)->side, Side::kAsk);
  EXPECT_EQ(b.find(11)->shares, 80u);
  EXPECT_EQ(fifo(b, Side::kAsk, 900), (std::vector<uint64_t>{2}));
  EXPECT_EQ(fifo(b, Side::kAsk, 901), (std::vector<uint64_t>{3, 11}));
  feed(b, {replace(2, 12, 50, 900)});  // same price: still loses priority (sole order here)
  EXPECT_EQ(fifo(b, Side::kAsk, 900), (std::vector<uint64_t>{12}));
  feed(b, {add(4, 'S', 10, 901), replace(3, 13, 100, 901)});  // same price, goes behind 11 and 4
  EXPECT_EQ(fifo(b, Side::kAsk, 901), (std::vector<uint64_t>{11, 4, 13}));
  EXPECT_EQ(b.book(kLoc).asks.at(901).shares, 190u);
  EXPECT_EQ(b.errors().any(), 0u);
  EXPECT_TRUE(b.check_invariants());
}

TEST(Book, AnomaliesAreCountedNotFatal) {
  OrderBook b;
  feed(b, {exec(99, 10), cancel(98, 1), del(97), replace(96, 95, 1, 1)});
  EXPECT_EQ(b.errors().unknown_ref, 4u);
  feed(b, {add(1, 'B', 10, 100), add(1, 'B', 10, 100)});
  EXPECT_EQ(b.errors().duplicate_ref, 1u);
  feed(b, {exec(1, 11)});
  EXPECT_EQ(b.errors().over_execute, 1u);
  EXPECT_EQ(b.live_orders(), 0u);  // clamped, so the order is gone
  feed(b, {add(2, 'X', 10, 100)});
  EXPECT_EQ(b.errors().bad_side, 1u);
  feed(b, {add(3, 'B', 10, 100), exec(3, 1, kLoc + 1)});
  EXPECT_EQ(b.errors().locate_mismatch, 1u);
  EXPECT_TRUE(b.check_invariants());
}

TEST(Book, HiddenCrossAndBrokenTradesDoNotTouchBook) {
  OrderBook b;
  feed(b, {add(1, 'B', 100, 100)});
  feed(b, {Msg('P', 44).hdr(kLoc, 0, 9).be(11, 8, 0).str(19, "B").be(20, 4, 500).str(24, "TEST    ").be(32, 4, 100).be(36, 8, 5),
           Msg('Q', 40).hdr(kLoc, 0, 9).be(11, 8, 1000).str(19, "TEST    ").be(27, 4, 100).be(31, 8, 6).str(39, "O"),
           Msg('B', 19).hdr(kLoc, 0, 9).be(11, 8, 5)});
  EXPECT_EQ(b.book(kLoc).bids.at(100).shares, 100u);
  EXPECT_EQ(b.counters().hidden_trades, 1u);
  EXPECT_EQ(b.counters().cross_trades, 1u);
  EXPECT_EQ(b.counters().broken_trades, 1u);
}

TEST(Book, CrossedAndLockedDetected) {
  OrderBook b;
  feed(b, {add(1, 'B', 1, 100), add(2, 'S', 1, 100)});
  EXPECT_EQ(b.counters().locked_after_update, 1u);
  feed(b, {add(3, 'B', 1, 101)});
  EXPECT_EQ(b.counters().crossed_after_update, 1u);
}

TEST(Book, BooksAreIndependentPerLocate) {
  OrderBook b;
  feed(b, {add(1, 'B', 10, 100, 1), add(2, 'B', 20, 200, 2)});
  EXPECT_EQ(b.book(1).best_bid(), 100u);
  EXPECT_EQ(b.book(2).best_bid(), 200u);
  feed(b, {exec(2, 20, 2)});
  EXPECT_TRUE(b.book(2).bids.empty());
  EXPECT_EQ(b.book(1).bids.at(100).shares, 10u);
}

// Property test: random valid op streams vs a brute-force model that keeps
// only a ref -> (side, price, shares, seq) map and recomputes levels from it.
TEST(Book, RandomStreamsMatchBruteForceModel) {
  struct M { Side s; uint32_t px; uint32_t sh; uint64_t seq; };
  std::mt19937_64 rng(12345);
  for (int trial = 0; trial < 30; ++trial) {
    OrderBook b;
    std::map<uint64_t, M> model;
    uint64_t next_ref = 1, seq = 0;
    for (int step = 0; step < 3000; ++step) {
      const int op = static_cast<int>(rng() % 10);
      std::vector<uint64_t> live;
      for (auto& [r, m] : model) live.push_back(r);
      if (op < 4 || live.empty()) {
        const char side = rng() % 2 ? 'B' : 'S';
        const uint32_t px = 1000 + static_cast<uint32_t>(rng() % 20);
        const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 500);
        feed(b, {add(next_ref, side, sh, px)});
        model[next_ref] = {side == 'B' ? Side::kBid : Side::kAsk, px, sh, seq++};
        ++next_ref;
        continue;
      }
      const uint64_t ref = live[rng() % live.size()];
      M& m = model[ref];
      if (op < 6) {  // execute or cancel part or all
        const uint32_t q = 1 + static_cast<uint32_t>(rng() % m.sh);
        if (op == 4) feed(b, {exec(ref, q)}); else feed(b, {cancel(ref, q)});
        m.sh -= q;
        if (m.sh == 0) model.erase(ref);
      } else if (op < 8) {
        feed(b, {del(ref)});
        model.erase(ref);
      } else {
        const uint32_t px = 1000 + static_cast<uint32_t>(rng() % 20);
        const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 500);
        feed(b, {replace(ref, next_ref, sh, px)});
        const Side s = m.s;
        model.erase(ref);
        model[next_ref] = {s, px, sh, seq++};
        ++next_ref;
      }
    }
    ASSERT_EQ(b.errors().any(), 0u);
    ASSERT_TRUE(b.check_invariants());
    ASSERT_EQ(b.live_orders(), model.size());
    // Rebuild levels from the model: shares and FIFO order (by seq) per price.
    std::map<std::pair<int, uint32_t>, std::vector<std::pair<uint64_t, uint64_t>>> lv;
    for (auto& [r, m] : model) lv[{static_cast<int>(m.s), m.px}].push_back({m.seq, r});
    size_t levels = 0;
    for (auto& [key, v] : lv) {
      std::sort(v.begin(), v.end());
      std::vector<uint64_t> want;
      uint64_t shares = 0;
      for (auto& [s, r] : v) { want.push_back(r); shares += model[r].sh; }
      const Side side = static_cast<Side>(key.first);
      ASSERT_EQ(fifo(b, side, key.second), want);
      const auto& bk = b.book(kLoc);
      ASSERT_EQ((side == Side::kBid ? bk.bids.at(key.second) : bk.asks.at(key.second)).shares, shares);
      ++levels;
    }
    ASSERT_EQ(b.book(kLoc).bids.size() + b.book(kLoc).asks.size(), levels);
  }
}

// ---------------------------------------------------------------------------
// Differential test: all book implementations must agree on top of book after
// every message, plus counters, errors and invariants, on random streams that
// span several symbols, wide price ranges, and deliberate anomalies.
#include "lob/book/fast_book.hpp"
#include "lob/book/top_digest.hpp"

namespace {

std::vector<uint8_t> random_stream(uint64_t seed, int n, bool anomalies) {
  std::mt19937_64 rng(seed);
  struct L { uint16_t loc; uint32_t sh; };
  std::map<uint64_t, L> live;
  std::vector<uint8_t> out;
  uint64_t next_ref = 1;
  auto emit = [&](const Msg& m) { out.insert(out.end(), m.b.begin(), m.b.end()); };
  for (int i = 0; i < n; ++i) {
    const int op = static_cast<int>(rng() % 12);
    const uint16_t loc = static_cast<uint16_t>(1 + rng() % 4);
    // Mix tight (near-touch) and wide price ranges to stress vector levels.
    const uint32_t px = rng() % 4 ? 10000 + static_cast<uint32_t>(rng() % 40)
                                  : 5000 + static_cast<uint32_t>(rng() % 10000);
    if (anomalies && op == 11) {
      switch (rng() % 3) {
        case 0: emit(exec(9'000'000 + rng() % 100, 5, loc)); break;      // unknown ref
        case 1: if (!live.empty()) emit(add(live.begin()->first, 'B', 1, px, loc)); break;  // dup
        case 2: if (!live.empty()) { auto it = live.begin(); emit(exec(it->first, it->second.sh + 7, it->second.loc)); live.erase(it); } break;  // over-exec
      }
      continue;
    }
    if (op < 5 || live.empty()) {
      const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 1000);
      emit(add(next_ref, rng() % 2 ? 'B' : 'S', sh, px, loc));
      live[next_ref++] = {loc, sh};
      continue;
    }
    auto it = live.begin();
    std::advance(it, static_cast<long>(rng() % live.size()));
    const uint64_t ref = it->first;
    L& o = it->second;
    if (op < 8) {
      const uint32_t q = 1 + static_cast<uint32_t>(rng() % o.sh);
      if (op < 7) emit(exec(ref, q, o.loc));
      else emit(Msg('X', 23).hdr(o.loc, 0, g_ts++).be(11, 8, ref).be(19, 4, q));
      o.sh -= q;
      if (o.sh == 0) live.erase(it);
    } else if (op < 10) {
      emit(Msg('D', 19).hdr(o.loc, 0, g_ts++).be(11, 8, ref));
      live.erase(it);
    } else {
      const uint32_t sh = 1 + static_cast<uint32_t>(rng() % 1000);
      emit(Msg('U', 35).hdr(o.loc, 0, g_ts++).be(11, 8, ref).be(19, 8, next_ref).be(27, 4, sh).be(31, 4, px));
      const uint16_t l = o.loc;
      live.erase(it);
      live[next_ref++] = {l, sh};
    }
  }
  return out;
}

template <class B>
std::unique_ptr<lob::book::TopDigest<B>> run_digest(const std::vector<uint8_t>& buf) {
  auto b = std::make_unique<lob::book::TopDigest<B>>();
  auto r = lob::itch::parse(buf.data(), buf.size(), *b);
  EXPECT_EQ(r.status, lob::itch::ParseStatus::kOk);
  return b;
}

}  // namespace

TEST(BookDiff, AllImplementationsAgreeOnRandomStreams) {
  using namespace lob::book;
  for (uint64_t seed = 1; seed <= 20; ++seed) {
    for (bool anomalies : {false, true}) {
      auto buf = random_stream(seed, 20000, anomalies);
      auto base = run_digest<OrderBook>(buf);
      auto pm = run_digest<PoolMapBook>(buf);
      auto om = run_digest<OpenMapBook>(buf);
      auto ov = run_digest<OpenVecBook>(buf);
      ASSERT_TRUE(base->check_invariants());
      ASSERT_TRUE(pm->check_invariants()) << seed;
      ASSERT_TRUE(om->check_invariants()) << seed;
      ASSERT_TRUE(ov->check_invariants()) << seed;
      ASSERT_EQ(base->hash, pm->hash) << seed;
      ASSERT_EQ(base->hash, om->hash) << seed;
      ASSERT_EQ(base->hash, ov->hash) << seed;
      ASSERT_EQ(base->live_orders(), ov->live_orders());
      ASSERT_EQ(base->errors().any(), ov->errors().any());
      ASSERT_EQ(base->errors().unknown_ref, om->errors().unknown_ref);
      ASSERT_EQ(base->errors().duplicate_ref, om->errors().duplicate_ref);
      ASSERT_EQ(base->errors().over_execute, pm->errors().over_execute);
      ASSERT_EQ(base->counters().executed_shares, ov->counters().executed_shares);
      ASSERT_EQ(base->counters().crossed_after_update, ov->counters().crossed_after_update);
      ASSERT_EQ(base->counters().locked_after_update, om->counters().locked_after_update);
      if (anomalies) ASSERT_GT(base->errors().any(), 0u);
    }
  }
}

TEST(BookDiff, VecLevelsFifoAndReplace) {
  lob::book::OpenVecBook b;
  auto buf = cat({add(1, 'S', 100, 900), add(2, 'S', 100, 900), add(3, 'S', 100, 901),
                  replace(1, 11, 80, 901), add(4, 'B', 5, 850), add(5, 'B', 5, 899),
                  add(6, 'B', 5, 870)});
  ASSERT_EQ(lob::itch::parse(buf.data(), buf.size(), b).status, lob::itch::ParseStatus::kOk);
  const auto& st = b.stock(kLoc);
  EXPECT_EQ(b.fifo_of(st.asks, 901), (std::vector<uint64_t>{3, 11}));
  EXPECT_EQ(b.fifo_of(st.asks, 900), (std::vector<uint64_t>{2}));
  EXPECT_EQ(b.top(kLoc).bid_px, 899u);
  EXPECT_EQ(b.top(kLoc).ask_px, 900u);
  EXPECT_EQ(st.bids.size(), 3u);
  EXPECT_TRUE(b.check_invariants());
}

TEST(BookDiff, OpenIndexChurnAndRehash) {
  lob::book::OpenIndex ix;
  std::map<uint64_t, uint32_t> ref;
  std::mt19937_64 rng(7);
  for (uint32_t i = 0; i < 3'000'000; ++i) {  // forces at least one rehash past 2M live
    const uint64_t k = rng() % 5'000'000;
    if (rng() % 3) { if (ix.insert(k, i)) ref.emplace(k, i); else ASSERT_TRUE(ref.count(k)); }
    else { ix.erase(k); ref.erase(k); }
  }
  ASSERT_EQ(ix.size(), ref.size());
  for (auto& [k, v] : ref) ASSERT_EQ(ix.find(k), v);
  for (uint64_t k = 5'000'000; k < 5'001'000; ++k) ASSERT_EQ(ix.find(k), lob::book::kNil);
}

// The invariant checker must be able to FAIL: corrupt internal state through
// test-only subclasses and confirm each kind of corruption is detected.
namespace {
struct CorruptStd : lob::book::OrderBook {
  void bump_level_shares() { books_[kLoc].bids.begin()->second.shares += 1; }
  void bump_order_shares() { orders_.begin()->second.shares += 1; }
  void drop_from_index() { orders_.erase(orders_.begin()); }
};
template <class B>
struct CorruptFast : B {
  void bump_level_shares() {
    auto& lv = const_cast<lob::book::PLevel&>(this->stocks_[kLoc].bids.best());
    lv.shares += 1;
  }
  void bump_order_shares() { this->pool_[0].shares += 1; }
  void break_link() { this->pool_[0].prev = 12345; }
};
struct CorruptVec : lob::book::OpenVecBook {
  void swap_levels() {  // two bid levels out of order
    auto& v = this->stocks_[kLoc].bids.v;
    std::swap(v[0], v[1]);
  }
};
std::vector<uint8_t> small_book() {
  return cat({add(1, 'B', 100, 1000), add(2, 'B', 50, 1000), add(3, 'S', 70, 1005)});
}
}  // namespace

TEST(Invariants, CheckerDetectsCorruptionStd) {
  auto buf = small_book();
  for (int k = 0; k < 3; ++k) {
    CorruptStd b;
    lob::itch::parse(buf.data(), buf.size(), b);
    ASSERT_TRUE(b.check_invariants());
    if (k == 0) b.bump_level_shares();
    if (k == 1) b.bump_order_shares();
    if (k == 2) b.drop_from_index();
    EXPECT_FALSE(b.check_invariants()) << k;
  }
}

template <class B>
void corruption_detected() {
  auto buf = small_book();
  for (int k = 0; k < 3; ++k) {
    CorruptFast<B> b;
    lob::itch::parse(buf.data(), buf.size(), b);
    ASSERT_TRUE(b.check_invariants());
    if (k == 0) b.bump_level_shares();
    if (k == 1) b.bump_order_shares();
    if (k == 2) b.break_link();
    EXPECT_FALSE(b.check_invariants()) << k;
  }
}
TEST(Invariants, CheckerDetectsCorruptionPool) { corruption_detected<lob::book::PoolMapBook>(); }
TEST(Invariants, CheckerDetectsCorruptionOpen) { corruption_detected<lob::book::OpenMapBook>(); }
TEST(Invariants, CheckerDetectsCorruptionVec) { corruption_detected<lob::book::OpenVecBook>(); }

TEST(Invariants, CheckerDetectsUnsortedVecLevels) {
  auto buf = cat({add(1, 'B', 100, 1000), add(2, 'B', 50, 1001), add(3, 'S', 70, 1005)});
  CorruptVec b;
  lob::itch::parse(buf.data(), buf.size(), b);
  ASSERT_TRUE(b.check_invariants());
  b.swap_levels();
  EXPECT_FALSE(b.check_invariants());
}

// best_levels(): top-N levels per side, best first, for both book families.
template <class B>
std::vector<uint64_t> levels_of(const B& b, lob::book::Side s, size_t n) {
  std::vector<uint64_t> out;
  b.best_levels(kLoc, s, n, [&](uint64_t px, uint64_t sh, uint64_t cnt) {
    out.push_back(px); out.push_back(sh); out.push_back(cnt);
  });
  return out;
}

template <class B>
void check_best_levels() {
  B b;
  auto buf = cat({add(1, 'B', 100, 1000), add(2, 'B', 50, 1003), add(3, 'B', 10, 1003),
                  add(4, 'B', 5, 999), add(5, 'S', 70, 1010), add(6, 'S', 30, 1008),
                  add(7, 'B', 1, 990), add(8, 'B', 2, 991), add(9, 'B', 3, 992)});
  ASSERT_EQ(lob::itch::parse(buf.data(), buf.size(), b).status, lob::itch::ParseStatus::kOk);
  using lob::book::Side;
  // 6 bid levels exist; asking for 5 returns the best 5, best (highest) first.
  EXPECT_EQ(levels_of(b, Side::kBid, 5),
            (std::vector<uint64_t>{1003, 60, 2, 1000, 100, 1, 999, 5, 1, 992, 3, 1, 991, 2, 1}));
  EXPECT_EQ(levels_of(b, Side::kAsk, 5), (std::vector<uint64_t>{1008, 30, 1, 1010, 70, 1}));
  EXPECT_TRUE(levels_of(b, Side::kAsk, 0).empty());
}
TEST(BestLevels, StdBook) { check_best_levels<lob::book::OrderBook>(); }
TEST(BestLevels, VecBook) { check_best_levels<lob::book::OpenVecBook>(); }
TEST(BestLevels, OpenMapBook) { check_best_levels<lob::book::OpenMapBook>(); }
