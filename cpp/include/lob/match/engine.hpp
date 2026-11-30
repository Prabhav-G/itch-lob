#pragma once
// Single-symbol price-time priority matching engine (M4a).
//
// Rules (also in docs/DESIGN.md, "Matching engine"):
//  - Price-time priority: better price first; at equal price, earlier arrival.
//  - Trades execute at the RESTING order's price.
//  - Order types: Limit (rests if not fully filled), IOC (limit price, never
//    rests: remainder cancelled), Market (no price limit, never rests).
//  - Self-match prevention (owner != 0): if the best contra order belongs to
//    the same owner, the INCOMING order's remainder is cancelled
//    ("cancel newest"). Owner 0 means "no self-match prevention".
//  - Cancel: removes a resting order.
//  - Replace (cancel/replace): same price and quantity <= remaining keeps time
//    priority (a pure size reduction). Any price change or size increase
//    removes the order and re-enters it at the back of the queue as a new
//    limit order with the same id, which may trade immediately if marketable.
//  - Rejects: duplicate id (an id that is currently resting; ids of orders
//    already filled or cancelled may be reused), zero quantity, zero price on
//    a limit/IOC order, unknown id on cancel/replace (including orders that
//    have already fully filled).
// Every outcome is reported through a sink callback as Report records:
//  Ack, Reject, Fill (one per side of each trade), Cancelled, Replaced.
//
// Data structures reuse the M2 results: pooled orders with intrusive FIFO
// links, open-addressing id index, sorted-vector price levels (best at back).
#include <cstddef>
#include <cstdint>
#include <vector>

#include "lob/book/fast_book.hpp"  // OpenIndex, VecLevels, PLevel, Side, kNil

namespace lob::match {

using book::Side;

enum class OrdType : uint8_t { kLimit, kIOC, kMarket };
enum class ExecType : uint8_t { kAck, kReject, kFill, kCancelled, kReplaced };
enum class Reason : uint8_t {
  kNone, kDuplicateId, kUnknownId, kZeroQty, kBadPrice, kSelfMatch, kIOCRemainder,
  kMarketRemainder, kUserCancel
};

struct NewOrder {
  uint64_t id;
  uint32_t owner;  // 0 = no self-match prevention
  Side side;
  OrdType type;
  uint32_t price;  // ignored for Market
  uint32_t qty;
};

struct Report {
  ExecType type;
  Reason reason;
  uint64_t order_id;
  uint64_t contra_id;  // Fill only
  uint32_t price;      // Fill: trade price
  uint32_t qty;        // Fill: traded quantity; Cancelled: quantity removed
  uint32_t leaves;     // remaining open quantity after this event
  bool operator==(const Report&) const = default;
};

class Engine {
 public:
  explicit Engine(size_t expected_orders = 1u << 16)
      : index_(expected_orders * 2) {
    pool_.reserve(expected_orders);
  }

  template <class Sink>
  void submit(const NewOrder& o, Sink&& sink) {
    if (o.qty == 0) return reject(o.id, Reason::kZeroQty, sink);
    if (o.type != OrdType::kMarket && o.price == 0) return reject(o.id, Reason::kBadPrice, sink);
    if (index_.find(o.id) != book::kNil) return reject(o.id, Reason::kDuplicateId, sink);
    sink(Report{ExecType::kAck, Reason::kNone, o.id, 0, o.price, o.qty, o.qty});
    execute(o.id, o.owner, o.side, o.type, o.price, o.qty, sink);
  }

  template <class Sink>
  void cancel(uint64_t id, Sink&& sink) {
    const uint32_t s = index_.find(id);
    if (s == book::kNil) return reject(id, Reason::kUnknownId, sink);
    const uint32_t q = pool_[s].qty;
    unlink(s);
    sink(Report{ExecType::kCancelled, Reason::kUserCancel, id, 0, 0, q, 0});
  }

  template <class Sink>
  void replace(uint64_t id, uint32_t new_price, uint32_t new_qty, Sink&& sink) {
    const uint32_t s = index_.find(id);
    if (s == book::kNil) return reject(id, Reason::kUnknownId, sink);
    if (new_qty == 0) return reject(id, Reason::kZeroQty, sink);
    if (new_price == 0) return reject(id, Reason::kBadPrice, sink);
    Ord& o = pool_[s];
    if (new_price == o.price && new_qty <= o.qty) {  // size reduction: keeps priority
      level_of(o.side, o.price)->shares -= o.qty - new_qty;
      o.qty = new_qty;
      sink(Report{ExecType::kReplaced, Reason::kNone, id, 0, new_price, new_qty, new_qty});
      return;
    }
    const uint32_t owner = o.owner;
    const Side side = o.side;
    unlink(s);
    sink(Report{ExecType::kReplaced, Reason::kNone, id, 0, new_price, new_qty, new_qty});
    execute(id, owner, side, OrdType::kLimit, new_price, new_qty, sink);
  }

  // ---- queries ----
  bool has_bid() const { return !bids_.empty(); }
  bool has_ask() const { return !asks_.empty(); }
  uint32_t best_bid() const { return bids_.best().price; }
  uint32_t best_ask() const { return asks_.best().price; }
  size_t resting() const { return index_.size(); }
  // Remaining quantity of a resting order (0 if not resting).
  uint32_t leaves(uint64_t id) const {
    const uint32_t s = index_.find(id);
    return s == book::kNil ? 0 : pool_[s].qty;
  }
  // Price of a resting order (0 if not resting).
  uint32_t price_of(uint64_t id) const {
    const uint32_t s = index_.find(id);
    return s == book::kNil ? 0 : pool_[s].price;
  }
  template <class F> void for_each_level(Side side, F&& f) const {  // best first
    if (side == Side::kBid) bids_.for_each(f); else asks_.for_each(f);
  }
  // Order ids at a price level, oldest first.
  std::vector<uint64_t> queue(Side side, uint32_t price) const {
    std::vector<uint64_t> out;
    const book::PLevel* l = const_cast<Engine*>(this)->level_of(side, price);
    if (l) for (uint32_t s = l->head; s != book::kNil; s = pool_[s].next) out.push_back(pool_[s].id);
    return out;
  }

  // Full consistency check: links, level totals, ordering, index, and that
  // the book is never crossed (a resting book must not be marketable).
  bool check_invariants() const {
    size_t seen = 0;
    bool ok = true;
    auto side_check = [&](const auto& levels, Side side) {
      bool first = true;
      uint32_t prev_px = 0;
      levels.for_each([&](const book::PLevel& lv) {
        if (!first && (side == Side::kBid ? lv.price >= prev_px : lv.price <= prev_px)) ok = false;
        first = false;
        prev_px = lv.price;
        uint64_t sum = 0;
        uint32_t n = 0, prev = book::kNil;
        for (uint32_t s = lv.head; s != book::kNil; s = pool_[s].next) {
          const Ord& o = pool_[s];
          if (o.prev != prev || o.price != lv.price || o.side != side || o.qty == 0 ||
              index_.find(o.id) != s)
            ok = false;
          sum += o.qty; ++n; prev = s;
        }
        if (prev != lv.tail || n != lv.orders || n == 0 || sum != lv.shares) ok = false;
        seen += n;
      });
    };
    side_check(bids_, Side::kBid);
    side_check(asks_, Side::kAsk);
    if (has_bid() && has_ask() && best_bid() >= best_ask()) ok = false;
    return ok && seen == index_.size();
  }

 private:
  struct Ord {
    uint64_t id;
    uint32_t owner, price, qty;
    uint32_t prev, next;
    Side side;
  };
  using Bids = book::VecLevels<std::greater<uint32_t>>;
  using Asks = book::VecLevels<std::less<uint32_t>>;

  template <class Sink>
  void reject(uint64_t id, Reason r, Sink& sink) {
    sink(Report{ExecType::kReject, r, id, 0, 0, 0, 0});
  }

  book::PLevel* level_of(Side side, uint32_t px) {
    return side == Side::kBid ? bids_.find(px) : asks_.find(px);
  }

  template <class Sink>
  void execute(uint64_t id, uint32_t owner, Side side, OrdType type, uint32_t price, uint32_t qty,
               Sink& sink) {
    uint32_t left = qty;
    // Match against the opposite side while it is marketable.
    while (left > 0) {
      const bool contra_empty = side == Side::kBid ? asks_.empty() : bids_.empty();
      if (contra_empty) break;
      const book::PLevel& best = side == Side::kBid ? asks_.best() : bids_.best();
      if (type != OrdType::kMarket &&
          (side == Side::kBid ? best.price > price : best.price < price))
        break;  // not marketable at this price
      const uint32_t s = best.head;
      Ord& rest = pool_[s];
      if (owner != 0 && rest.owner == owner) {  // self-match prevention: cancel newest
        sink(Report{ExecType::kCancelled, Reason::kSelfMatch, id, 0, 0, left, 0});
        return;
      }
      const uint32_t q = left < rest.qty ? left : rest.qty;
      const uint32_t px = rest.price;
      const uint64_t rid = rest.id;
      left -= q;
      rest.qty -= q;
      level_of(rest.side, px)->shares -= q;
      const uint32_t rest_leaves = rest.qty;
      sink(Report{ExecType::kFill, Reason::kNone, rid, id, px, q, rest_leaves});
      sink(Report{ExecType::kFill, Reason::kNone, id, rid, px, q, left});
      if (rest_leaves == 0) unlink(s);
    }
    if (left == 0) return;
    if (type == OrdType::kLimit) {
      rest_order(id, owner, side, price, left);
      return;
    }
    sink(Report{ExecType::kCancelled,
                type == OrdType::kIOC ? Reason::kIOCRemainder : Reason::kMarketRemainder, id, 0, 0,
                left, 0});
  }

  void rest_order(uint64_t id, uint32_t owner, Side side, uint32_t price, uint32_t qty) {
    uint32_t s;
    if (free_ != book::kNil) { s = free_; free_ = pool_[s].next; }
    else { pool_.emplace_back(); s = static_cast<uint32_t>(pool_.size() - 1); }
    index_.insert(id, s);
    book::PLevel& lv = side == Side::kBid ? bids_.get_or_add(price) : asks_.get_or_add(price);
    pool_[s] = Ord{id, owner, price, qty, lv.tail, book::kNil, side};
    if (lv.tail != book::kNil) pool_[lv.tail].next = s; else lv.head = s;
    lv.tail = s;
    lv.shares += qty;
    ++lv.orders;
  }

  // Remove a resting order (its remaining qty) from its level and the index.
  void unlink(uint32_t s) {
    Ord& o = pool_[s];
    book::PLevel* lv = level_of(o.side, o.price);
    if (o.prev != book::kNil) pool_[o.prev].next = o.next; else lv->head = o.next;
    if (o.next != book::kNil) pool_[o.next].prev = o.prev; else lv->tail = o.prev;
    lv->shares -= o.qty;
    if (--lv->orders == 0) {
      if (o.side == Side::kBid) bids_.erase(o.price); else asks_.erase(o.price);
    }
    index_.erase(o.id);
    o.next = free_;
    free_ = s;
  }

  Bids bids_;
  Asks asks_;
  std::vector<Ord> pool_;
  uint32_t free_ = book::kNil;
  book::OpenIndex index_;
};

}  // namespace lob::match
