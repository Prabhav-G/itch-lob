#pragma once
// Policy-based order book used for the M2 data-structure ablations.
//
//   BasicBook<Index, Levels>
//     Orders  : always pooled in one std::vector<Order> with a free list; each
//               order is an intrusive doubly-linked node inside its price level
//               (FIFO = time priority). No per-order heap allocation.
//     Index   : order_ref -> pool slot.   StdIndex (std::unordered_map) or
//               OpenIndex (linear-probing open addressing, backward-shift delete).
//     Levels  : price -> Level, per side.  MapLevels (std::map) or
//               VecLevels (sorted std::vector, best price at the BACK, so the
//               levels that change most are a short scan from the end and
//               inserting/erasing near the touch moves few elements).
//
// ITCH semantics and anomaly counting match the baseline lob::book::OrderBook;
// tests and the full-day top-of-book digest check that they agree exactly.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

#include "lob/book/order_book.hpp"  // Side, BookErrors, BookCounters
#include "lob/itch/parser.hpp"

namespace lob::book {

inline constexpr uint32_t kNil = 0xFFFFFFFFu;

struct PoolOrder {
  uint64_t ref;
  uint32_t shares;
  uint32_t price;
  uint32_t prev, next;  // intrusive FIFO links (pool slots), kNil at the ends
  uint16_t locate;
  Side side;
};

struct PLevel {
  uint32_t price = 0;
  uint32_t orders = 0;
  uint64_t shares = 0;
  uint32_t head = kNil, tail = kNil;  // oldest .. newest
};

struct TopOfBook {
  uint32_t bid_px = 0, ask_px = 0;
  uint64_t bid_sh = 0, ask_sh = 0;
};

// ---------------- index policies ----------------

struct StdIndex {
  std::unordered_map<uint64_t, uint32_t> m;
  // hint 0 = full-day default.
  explicit StdIndex(size_t hint = 0) { m.reserve(hint ? hint : size_t{1} << 20); }
  uint32_t find(uint64_t ref) const {
    auto it = m.find(ref);
    return it == m.end() ? kNil : it->second;
  }
  bool insert(uint64_t ref, uint32_t slot) { return m.emplace(ref, slot).second; }
  void erase(uint64_t ref) { m.erase(ref); }
  size_t size() const { return m.size(); }
};

// Open addressing, linear probing, power-of-two capacity, load factor <= 0.5.
// Deletion uses backward-shift, so there are no tombstones and probe lengths
// stay short under the heavy add/delete churn of an ITCH day.
class OpenIndex {
 public:
  // hint = initial slot count, rounded up to a power of two; 0 = full-day default.
  explicit OpenIndex(size_t hint = 0) {
    size_t cap = 16;
    while (cap < hint) cap <<= 1;
    rehash(hint ? cap : size_t{1} << 22);
  }
  uint32_t find(uint64_t ref) const {
    for (size_t i = home(ref);; i = (i + 1) & mask_) {
      const Slot& s = slots_[i];
      if (s.slot == kNil) return kNil;
      if (s.ref == ref) return s.slot;
    }
  }
  bool insert(uint64_t ref, uint32_t slot) {
    if ((size_ + 1) * 2 > slots_.size()) rehash(slots_.size() * 2);
    for (size_t i = home(ref);; i = (i + 1) & mask_) {
      Slot& s = slots_[i];
      if (s.slot == kNil) { s = {ref, slot}; ++size_; return true; }
      if (s.ref == ref) return false;
    }
  }
  void erase(uint64_t ref) {
    size_t i = home(ref);
    for (;; i = (i + 1) & mask_) {
      if (slots_[i].slot == kNil) return;
      if (slots_[i].ref == ref) break;
    }
    // Backward-shift: pull later entries of the cluster into the hole if their
    // home position is not between the hole and their current position.
    size_t hole = i;
    for (size_t j = (hole + 1) & mask_;; j = (j + 1) & mask_) {
      if (slots_[j].slot == kNil) break;
      const size_t h = home(slots_[j].ref);
      const bool movable = (j > hole) ? (h <= hole || h > j) : (h <= hole && h > j);
      if (movable) { slots_[hole] = slots_[j]; hole = j; }
    }
    slots_[hole].slot = kNil;
    --size_;
  }
  size_t size() const { return size_; }

 private:
  struct Slot { uint64_t ref = 0; uint32_t slot = kNil; };
  size_t home(uint64_t ref) const {
    return static_cast<size_t>((ref * 0x9E3779B97F4A7C15ull) >> shift_);
  }
  void rehash(size_t cap) {
    std::vector<Slot> old;
    old.swap(slots_);
    slots_.assign(cap, Slot{});
    mask_ = cap - 1;
    shift_ = 64u - static_cast<unsigned>(__builtin_ctzll(cap));
    size_ = 0;
    for (const Slot& s : old)
      if (s.slot != kNil) insert(s.ref, s.slot);
  }
  std::vector<Slot> slots_;
  size_t mask_ = 0, size_ = 0;
  unsigned shift_ = 0;
};

// ---------------- level policies ----------------

// Better(a, b): a is a better price than b for this side.
template <class Better>
struct MapLevels {
  std::map<uint32_t, PLevel, Better> m;  // best = begin()
  PLevel* find(uint32_t px) {
    auto it = m.find(px);
    return it == m.end() ? nullptr : &it->second;
  }
  PLevel& get_or_add(uint32_t px) {
    auto [it, inserted] = m.try_emplace(px);
    if (inserted) it->second.price = px;
    return it->second;
  }
  void erase(uint32_t px) { m.erase(px); }
  bool empty() const { return m.empty(); }
  const PLevel& best() const { return m.begin()->second; }
  size_t size() const { return m.size(); }
  template <class F> void for_each(F&& f) const { for (auto& [p, l] : m) f(l); }
  template <class F> void for_each_best(size_t n, F&& f) const {
    size_t k = 0;
    for (auto it = m.begin(); it != m.end() && k < n; ++it, ++k) f(it->second);
  }
};

// Sorted vector, WORST price at index 0 and BEST at the back.
template <class Better>
struct VecLevels {
  std::vector<PLevel> v;
  // Scan from the back (best) toward worse prices: ITCH activity is
  // concentrated near the touch, so this is usually a few steps.
  PLevel* find(uint32_t px) {
    for (size_t i = v.size(); i-- > 0;) {
      if (v[i].price == px) return &v[i];
      if (!Better{}(v[i].price, px)) return nullptr;  // reached worse prices: absent
    }
    return nullptr;
  }
  PLevel& get_or_add(uint32_t px) {
    size_t i = v.size();
    while (i > 0 && Better{}(v[i - 1].price, px)) --i;  // skip better prices
    if (i > 0 && v[i - 1].price == px) return v[i - 1];
    PLevel l;
    l.price = px;
    return *v.insert(v.begin() + static_cast<std::ptrdiff_t>(i), l);
  }
  void erase(uint32_t px) {
    for (size_t i = v.size(); i-- > 0;)
      if (v[i].price == px) { v.erase(v.begin() + static_cast<std::ptrdiff_t>(i)); return; }
  }
  bool empty() const { return v.empty(); }
  const PLevel& best() const { return v.back(); }
  size_t size() const { return v.size(); }
  template <class F> void for_each(F&& f) const {
    for (size_t i = v.size(); i-- > 0;) f(v[i]);  // best first
  }
  template <class F> void for_each_best(size_t n, F&& f) const {
    for (size_t i = v.size(), k = 0; i-- > 0 && k < n; ++k) f(v[i]);
  }
};

struct MapPolicy {
  using Bids = MapLevels<std::greater<uint32_t>>;
  using Asks = MapLevels<std::less<uint32_t>>;
};
struct VecPolicy {
  using Bids = VecLevels<std::greater<uint32_t>>;
  using Asks = VecLevels<std::less<uint32_t>>;
};

// ---------------- the book ----------------

template <class Index, class LevelPolicy>
class BasicBook : public itch::NullHandler {
 public:
  struct Stock {
    typename LevelPolicy::Bids bids;
    typename LevelPolicy::Asks asks;
  };

  // pool_reserve / index_hint size the order pool and index up front. The
  // defaults suit a full trading day (and are what the benchmarks use); tests
  // and fuzzers pass small values so building a book is cheap.
  // num_locates: size of the per-symbol table (ITCH stock locates are 16-bit;
  // callers passing fewer must only send locates below it, as the fuzzer does).
  explicit BasicBook(size_t pool_reserve = size_t{1} << 23, size_t index_hint = 0,
                     size_t num_locates = 65536)
      : stocks_(num_locates), index_(index_hint) {
    pool_.reserve(pool_reserve);
  }

  using itch::NullHandler::on;
  void on(const itch::AddOrder& m) { add(m.h.stock_locate, m.order_ref, m.side, m.shares, m.price); }
  void on(const itch::AddOrderMpid& m) {
    add(m.h.stock_locate, m.order_ref, m.side, m.shares, m.price);
  }
  void on(const itch::OrderExecuted& m) {
    ++c_.executes;
    reduce(m.h.stock_locate, m.order_ref, m.executed_shares, true);
  }
  void on(const itch::OrderExecutedWithPrice& m) {
    ++c_.executes_with_price;
    reduce(m.h.stock_locate, m.order_ref, m.executed_shares, true);
  }
  void on(const itch::OrderCancel& m) {
    ++c_.cancels;
    reduce(m.h.stock_locate, m.order_ref, m.cancelled_shares, false);
  }
  void on(const itch::OrderDelete& m) {
    ++c_.deletes;
    const uint32_t s = index_.find(m.order_ref);
    if (s == kNil) { ++e_.unknown_ref; return; }
    if (pool_[s].locate != m.h.stock_locate) ++e_.locate_mismatch;
    remove(s);
  }
  void on(const itch::OrderReplace& m) {
    ++c_.replaces;
    const uint32_t s = index_.find(m.original_order_ref);
    if (s == kNil) { ++e_.unknown_ref; return; }
    if (pool_[s].locate != m.h.stock_locate) ++e_.locate_mismatch;
    const Side side = pool_[s].side;
    const uint16_t locate = pool_[s].locate;
    remove(s);
    insert(locate, m.new_order_ref, side, m.shares, m.price);
  }
  void on(const itch::Trade&) { ++c_.hidden_trades; }
  void on(const itch::CrossTrade&) { ++c_.cross_trades; }
  void on(const itch::BrokenTrade&) { ++c_.broken_trades; }

  TopOfBook top(uint16_t locate) const {
    const Stock& st = stocks_[locate];
    TopOfBook t;
    if (!st.bids.empty()) { t.bid_px = st.bids.best().price; t.bid_sh = st.bids.best().shares; }
    if (!st.asks.empty()) { t.ask_px = st.asks.best().price; t.ask_sh = st.asks.best().shares; }
    return t;
  }
  const Stock& stock(uint16_t locate) const { return stocks_[locate]; }
  // Visit up to n best levels on one side, best first: f(price, shares, orders).
  template <class F>
  void best_levels(uint16_t locate, Side side, size_t n, F&& f) const {
    auto g = [&](const PLevel& l) { f(l.price, l.shares, static_cast<uint64_t>(l.orders)); };
    if (side == Side::kBid) stocks_[locate].bids.for_each_best(n, g);
    else stocks_[locate].asks.for_each_best(n, g);
  }
  const BookErrors& errors() const { return e_; }
  const BookCounters& counters() const { return c_; }
  size_t live_orders() const { return index_.size(); }
  const PoolOrder* find(uint64_t ref) const {
    const uint32_t s = index_.find(ref);
    return s == kNil ? nullptr : &pool_[s];
  }
  // Order refs at one level, oldest first (tests / verification).
  template <class Levels>
  std::vector<uint64_t> fifo_of(const Levels& levels, uint32_t px) const {
    std::vector<uint64_t> out;
    auto* self = const_cast<Levels*>(&levels);
    if (PLevel* l = self->find(px))
      for (uint32_t s = l->head; s != kNil; s = pool_[s].next) out.push_back(pool_[s].ref);
    return out;
  }

  bool check_invariants() const {
    size_t seen = 0;
    for (size_t l = 0; l < stocks_.size(); ++l) {
      bool ok = true;
      auto check = [&](const PLevel& lv, Side side) {
        uint64_t sum = 0;
        uint32_t n = 0, prev = kNil;
        for (uint32_t s = lv.head; s != kNil; s = pool_[s].next) {
          const PoolOrder& o = pool_[s];
          if (o.prev != prev || o.price != lv.price || o.side != side || o.locate != l ||
              o.shares == 0 || index_.find(o.ref) != s)
            ok = false;
          sum += o.shares;
          ++n;
          prev = s;
        }
        if (prev != lv.tail || n != lv.orders || n == 0 || sum != lv.shares) ok = false;
        seen += n;
      };
      // for_each visits best first: bids must be strictly decreasing, asks
      // strictly increasing (catches an unsorted VecLevels, whose best() would
      // otherwise be wrong).
      bool first = true;
      uint32_t prev_px = 0;
      auto sorted = [&](const PLevel& lv, Side side) {
        if (!first && (side == Side::kBid ? lv.price >= prev_px : lv.price <= prev_px)) ok = false;
        first = false;
        prev_px = lv.price;
      };
      stocks_[l].bids.for_each([&](const PLevel& lv) { sorted(lv, Side::kBid); check(lv, Side::kBid); });
      first = true;
      stocks_[l].asks.for_each([&](const PLevel& lv) { sorted(lv, Side::kAsk); check(lv, Side::kAsk); });
      if (!ok) return false;
    }
    return seen == index_.size();
  }

 protected:  // protected so tests can corrupt state and prove check_invariants() detects it
  uint32_t alloc() {
    if (free_ != kNil) {
      const uint32_t s = free_;
      free_ = pool_[s].next;
      return s;
    }
    pool_.emplace_back();
    return static_cast<uint32_t>(pool_.size() - 1);
  }
  void release(uint32_t s) { pool_[s].next = free_; free_ = s; }

  void add(uint16_t locate, uint64_t ref, char side_ch, uint32_t shares, uint32_t price) {
    ++c_.adds;
    if (side_ch != 'B' && side_ch != 'S') { ++e_.bad_side; return; }
    insert(locate, ref, side_ch == 'B' ? Side::kBid : Side::kAsk, shares, price);
  }

  template <class Levels>
  void link(Levels& levels, uint32_t s) {
    PoolOrder& o = pool_[s];
    PLevel& lv = levels.get_or_add(o.price);
    o.prev = lv.tail;
    o.next = kNil;
    if (lv.tail != kNil) pool_[lv.tail].next = s; else lv.head = s;
    lv.tail = s;
    lv.shares += o.shares;
    ++lv.orders;
  }

  void insert(uint16_t locate, uint64_t ref, Side side, uint32_t shares, uint32_t price) {
    const uint32_t s = alloc();
    if (!index_.insert(ref, s)) { release(s); ++e_.duplicate_ref; return; }
    pool_[s] = PoolOrder{ref, shares, price, kNil, kNil, locate, side};
    Stock& st = stocks_[locate];
    if (side == Side::kBid) link(st.bids, s); else link(st.asks, s);
    c_.live_orders = index_.size();
    if (c_.live_orders > c_.peak_live_orders) c_.peak_live_orders = c_.live_orders;
    if (!st.bids.empty() && !st.asks.empty()) {
      const uint32_t bb = st.bids.best().price, ba = st.asks.best().price;
      if (bb > ba) ++c_.crossed_after_update;
      else if (bb == ba) ++c_.locked_after_update;
    }
  }

  template <class Levels>
  void unlink(Levels& levels, uint32_t s) {
    PoolOrder& o = pool_[s];
    PLevel* lv = levels.find(o.price);
    if (o.prev != kNil) pool_[o.prev].next = o.next; else lv->head = o.next;
    if (o.next != kNil) pool_[o.next].prev = o.prev; else lv->tail = o.prev;
    lv->shares -= o.shares;
    if (--lv->orders == 0) levels.erase(o.price);
  }

  void remove(uint32_t s) {
    PoolOrder& o = pool_[s];
    Stock& st = stocks_[o.locate];
    if (o.side == Side::kBid) unlink(st.bids, s); else unlink(st.asks, s);
    index_.erase(o.ref);
    release(s);
    c_.live_orders = index_.size();
  }

  template <class Levels>
  static PLevel* level_of(Levels& levels, uint32_t px) { return levels.find(px); }

  void reduce(uint16_t locate, uint64_t ref, uint32_t qty, bool execution) {
    const uint32_t s = index_.find(ref);
    if (s == kNil) { ++e_.unknown_ref; return; }
    PoolOrder& o = pool_[s];
    if (o.locate != locate) ++e_.locate_mismatch;
    if (qty > o.shares) {
      ++(execution ? e_.over_execute : e_.over_cancel);
      qty = o.shares;
    }
    if (execution) c_.executed_shares += qty;
    if (qty == o.shares) { remove(s); return; }
    Stock& st = stocks_[o.locate];
    PLevel* lv = o.side == Side::kBid ? level_of(st.bids, o.price) : level_of(st.asks, o.price);
    o.shares -= qty;
    lv->shares -= qty;
  }

  std::vector<Stock> stocks_;
  std::vector<PoolOrder> pool_;
  uint32_t free_ = kNil;
  Index index_;
  BookErrors e_;
  BookCounters c_;
};

using PoolMapBook = BasicBook<StdIndex, MapPolicy>;    // pooled orders, std containers
using OpenMapBook = BasicBook<OpenIndex, MapPolicy>;   // + open-addressing index
using OpenVecBook = BasicBook<OpenIndex, VecPolicy>;   // + sorted-vector levels

}  // namespace lob::book
