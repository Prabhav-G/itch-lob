#pragma once
// Order-level limit order book reconstruction from ITCH 5.0.
//
// BASELINE implementation (M2 ablation row 0): plain standard-library
// containers, chosen for obvious correctness. Faster variants are measured
// against this one on the same harness.
//
//   order index : std::unordered_map<order_ref, OrderRec>   (refs are day-unique
//                 across all symbols, so one global index)
//   price levels: std::map<price, Level> per side per stock locate
//   queue       : std::list<order_ref> per level, FIFO = time priority; each
//                 order keeps its list iterator for O(1) removal
//
// ITCH semantics handled:
//   A/F add; E execute (at the order's price); C execute at a different price
//   (book effect identical to E: shares come off the resting order);
//   X partial cancel; D delete; U replace = delete original + add new ref at the
//   new price/shares on the same side (loses time priority).
//   P (non-displayed), Q (cross) and B (broken trade) don't change the visible
//   book; they are counted.
// An order whose shares reach 0 via E/C/X is removed.
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "lob/itch/parser.hpp"

namespace lob::book {

enum class Side : uint8_t { kBid = 0, kAsk = 1 };

struct Level {
  uint64_t shares = 0;      // total displayed shares at this price
  uint32_t orders = 0;      // number of resting orders
  std::list<uint64_t> fifo; // order refs in time priority
};

struct OrderRec {
  uint32_t shares;
  uint32_t price;
  uint16_t locate;
  Side side;
  std::list<uint64_t>::iterator pos;
};

struct StockBook {
  std::map<uint32_t, Level, std::greater<uint32_t>> bids;  // best = begin()
  std::map<uint32_t, Level> asks;                           // best = begin()

  bool empty_bid() const { return bids.empty(); }
  bool empty_ask() const { return asks.empty(); }
  uint32_t best_bid() const { return bids.begin()->first; }
  uint32_t best_ask() const { return asks.begin()->first; }
};

// Anomaly counters. On a correct day all except crossed/locked (which can
// legitimately occur outside continuous trading) should be zero.
struct BookErrors {
  uint64_t unknown_ref = 0;    // E/C/X/D/U for an order ref not in the book
  uint64_t duplicate_ref = 0;  // A/F/U-new for a ref already live
  uint64_t over_execute = 0;   // executed more shares than resting
  uint64_t over_cancel = 0;    // cancelled more shares than resting
  uint64_t bad_side = 0;       // side not 'B'/'S'
  uint64_t locate_mismatch = 0;// message locate differs from the order's locate
  uint64_t any() const {
    return unknown_ref + duplicate_ref + over_execute + over_cancel + bad_side + locate_mismatch;
  }
};

struct BookCounters {
  uint64_t adds = 0, executes = 0, executes_with_price = 0, cancels = 0, deletes = 0,
           replaces = 0, hidden_trades = 0, cross_trades = 0, broken_trades = 0;
  uint64_t executed_shares = 0;   // via E and C (visible book)
  uint64_t live_orders = 0, peak_live_orders = 0;
  uint64_t crossed_after_update = 0;  // touched book has best bid >  best ask
  uint64_t locked_after_update = 0;   // touched book has best bid == best ask
};

class OrderBook : public itch::NullHandler {
 public:
  // expected_orders sizes the order index up front. The default suits a full
  // trading day; tests and fuzzers pass something small.
  // num_locates: size of the per-symbol table (ITCH stock locates are 16-bit).
  explicit OrderBook(size_t expected_orders = size_t{1} << 20, size_t num_locates = 65536)
      : books_(num_locates) {
    orders_.reserve(expected_orders);
  }

  using itch::NullHandler::on;
  void on(const itch::AddOrder& m) { add(m.h.stock_locate, m.order_ref, m.side, m.shares, m.price); }
  void on(const itch::AddOrderMpid& m) {
    add(m.h.stock_locate, m.order_ref, m.side, m.shares, m.price);
  }
  void on(const itch::OrderExecuted& m) {
    ++c_.executes;
    reduce(m.h.stock_locate, m.order_ref, m.executed_shares, /*execution=*/true);
  }
  void on(const itch::OrderExecutedWithPrice& m) {
    ++c_.executes_with_price;
    reduce(m.h.stock_locate, m.order_ref, m.executed_shares, /*execution=*/true);
  }
  void on(const itch::OrderCancel& m) {
    ++c_.cancels;
    reduce(m.h.stock_locate, m.order_ref, m.cancelled_shares, /*execution=*/false);
  }
  void on(const itch::OrderDelete& m) {
    ++c_.deletes;
    auto it = orders_.find(m.order_ref);
    if (it == orders_.end()) { ++e_.unknown_ref; return; }
    if (it->second.locate != m.h.stock_locate) ++e_.locate_mismatch;
    remove(it);
  }
  void on(const itch::OrderReplace& m) {
    ++c_.replaces;
    auto it = orders_.find(m.original_order_ref);
    if (it == orders_.end()) { ++e_.unknown_ref; return; }
    if (it->second.locate != m.h.stock_locate) ++e_.locate_mismatch;
    const Side side = it->second.side;
    const uint16_t locate = it->second.locate;
    remove(it);
    insert(locate, m.new_order_ref, side, m.shares, m.price);
  }
  void on(const itch::Trade&) { ++c_.hidden_trades; }
  void on(const itch::CrossTrade&) { ++c_.cross_trades; }
  void on(const itch::BrokenTrade&) { ++c_.broken_trades; }

  const StockBook& book(uint16_t locate) const { return books_[locate]; }
  // Visit up to n best levels on one side, best first: f(price, shares, orders).
  template <class F>
  void best_levels(uint16_t locate, Side side, size_t n, F&& f) const {
    const StockBook& b = books_[locate];
    auto visit = [&](const auto& levels) {
      size_t k = 0;
      for (auto it = levels.begin(); it != levels.end() && k < n; ++it, ++k)
        f(it->first, it->second.shares, static_cast<uint64_t>(it->second.orders));
    };
    if (side == Side::kBid) visit(b.bids); else visit(b.asks);
  }
  // Best bid/ask price and total shares (0 when a side is empty).
  template <class Top>
  Top top_as(uint16_t locate) const {
    const StockBook& b = books_[locate];
    Top t{};
    if (!b.bids.empty()) { t.bid_px = b.bids.begin()->first; t.bid_sh = b.bids.begin()->second.shares; }
    if (!b.asks.empty()) { t.ask_px = b.asks.begin()->first; t.ask_sh = b.asks.begin()->second.shares; }
    return t;
  }
  const BookErrors& errors() const { return e_; }
  const BookCounters& counters() const { return c_; }
  size_t live_orders() const { return orders_.size(); }
  const OrderRec* find(uint64_t ref) const {
    auto it = orders_.find(ref);
    return it == orders_.end() ? nullptr : &it->second;
  }

  // Full consistency check (slow; for tests and end-of-day): every level's
  // aggregate equals the sum over its orders, FIFO members exist with the
  // matching price/side/locate, and the index has no orphan orders.
  bool check_invariants() const {
    size_t seen = 0;
    for (size_t l = 0; l < books_.size(); ++l) {
      auto check_side = [&](const auto& levels, Side side) {
        bool first = true;
        uint32_t prev_px = 0;
        for (const auto& [price, lvl] : levels) {
          // best first: bids strictly decreasing, asks strictly increasing
          if (!first && (side == Side::kBid ? price >= prev_px : price <= prev_px)) return false;
          first = false;
          prev_px = price;
          if (lvl.fifo.empty() || lvl.orders != lvl.fifo.size()) return false;
          uint64_t sum = 0;
          for (uint64_t ref : lvl.fifo) {
            auto it = orders_.find(ref);
            if (it == orders_.end()) return false;
            const OrderRec& o = it->second;
            if (o.price != price || o.side != side || o.locate != l || o.shares == 0) return false;
            sum += o.shares;
          }
          if (sum != lvl.shares) return false;
          seen += lvl.fifo.size();
        }
        return true;
      };
      if (!check_side(books_[l].bids, Side::kBid) || !check_side(books_[l].asks, Side::kAsk))
        return false;
    }
    return seen == orders_.size();
  }

 protected:  // protected so tests can corrupt state and prove check_invariants() detects it
  template <class Levels>
  static Level& level_at(Levels& levels, uint32_t price) { return levels[price]; }

  void add(uint16_t locate, uint64_t ref, char side_ch, uint32_t shares, uint32_t price) {
    ++c_.adds;
    if (side_ch != 'B' && side_ch != 'S') { ++e_.bad_side; return; }
    insert(locate, ref, side_ch == 'B' ? Side::kBid : Side::kAsk, shares, price);
  }

  void insert(uint16_t locate, uint64_t ref, Side side, uint32_t shares, uint32_t price) {
    if (orders_.count(ref)) { ++e_.duplicate_ref; return; }
    StockBook& b = books_[locate];
    Level& lvl = side == Side::kBid ? level_at(b.bids, price) : level_at(b.asks, price);
    lvl.fifo.push_back(ref);
    lvl.shares += shares;
    ++lvl.orders;
    orders_.emplace(ref, OrderRec{shares, price, locate, side, std::prev(lvl.fifo.end())});
    c_.live_orders = orders_.size();
    if (c_.live_orders > c_.peak_live_orders) c_.peak_live_orders = c_.live_orders;
    check_cross(b);
  }

  void reduce(uint16_t locate, uint64_t ref, uint32_t qty, bool execution) {
    auto it = orders_.find(ref);
    if (it == orders_.end()) { ++e_.unknown_ref; return; }
    OrderRec& o = it->second;
    if (o.locate != locate) ++e_.locate_mismatch;
    if (qty > o.shares) {
      ++(execution ? e_.over_execute : e_.over_cancel);
      qty = o.shares;  // clamp so the book stays consistent; the error is counted
    }
    if (execution) c_.executed_shares += qty;
    StockBook& b = books_[o.locate];
    Level& lvl = o.side == Side::kBid ? b.bids.find(o.price)->second : b.asks.find(o.price)->second;
    o.shares -= qty;
    lvl.shares -= qty;
    if (o.shares == 0) remove(it);
  }

  void remove(std::unordered_map<uint64_t, OrderRec>::iterator it) {
    const OrderRec& o = it->second;
    StockBook& b = books_[o.locate];
    if (o.side == Side::kBid) erase_from(b.bids, o);
    else erase_from(b.asks, o);
    orders_.erase(it);
    c_.live_orders = orders_.size();
  }

  template <class Levels>
  static void erase_from(Levels& levels, const OrderRec& o) {
    auto lit = levels.find(o.price);
    Level& lvl = lit->second;
    lvl.shares -= o.shares;
    --lvl.orders;
    lvl.fifo.erase(o.pos);
    if (lvl.orders == 0) levels.erase(lit);
  }

  void check_cross(const StockBook& b) {
    if (b.empty_bid() || b.empty_ask()) return;
    if (b.best_bid() > b.best_ask()) ++c_.crossed_after_update;
    else if (b.best_bid() == b.best_ask()) ++c_.locked_after_update;
  }

  std::vector<StockBook> books_;
  std::unordered_map<uint64_t, OrderRec> orders_;
  BookErrors e_;
  BookCounters c_;
};

}  // namespace lob::book
