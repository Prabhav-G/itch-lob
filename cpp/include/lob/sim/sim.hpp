#pragma once
// Event-driven execution simulator (M4b).
//
// Replays a real ITCH day through the order book and lets a Strategy place
// "shadow" orders against it. Shadow orders never enter the replayed book
// (history can't be changed); fills are inferred from what the real market did.
//
// Clock and ordering: ITCH timestamps are the clock. Simulator events (order
// arrivals at the exchange, report deliveries, timers) are kept in a queue
// ordered by (time, sequence). Before each ITCH message with timestamp T, all
// simulator events with time < T run; events at exactly T run after that
// message. Same input + config => identical event sequence (deterministic).
//
// Latency: an order (or cancel) sent at time t reaches the exchange at
// t + latency_in_ns. A report generated at exchange time e reaches the
// strategy at e + latency_md_ns. Strategies read the CURRENT book when they
// decide, so the total reaction delay to an event is captured in
// latency_in_ns (see docs/DESIGN.md).
//
// Passive fills: ITCH identifies every order, so when a shadow order rests at
// a price level we record exactly which real orders are AHEAD of it (resting
// there at its arrival) and their shares. Cancels, partial cancels, replaces
// and executions of those orders shrink the queue ahead exactly. Whether an
// incoming real aggressor would have traded with the shadow order is modelled
// by a FillModel:
//   kQueue        (main) an execution on our side at a WORSE price than ours,
//                 or at our price on an order that is NOT ahead of us, would
//                 have hit us first: fill min(executed shares, our remaining).
//   kTradeThrough (pessimistic) only executions at a strictly worse price.
//   kTouch        (optimistic) any execution at our price or worse, ignoring
//                 the queue.
// An executed quantity is shared among our orders in priority order (better
// price, then earlier arrival), never counted twice. Separately, a real order
// ADDED on the opposite side at a price that crosses a resting shadow order
// would have traded with it on arrival: it fills us at our price (strictly
// crossing for kTradeThrough).
// Hidden executions (P), crosses (Q) and executions at a price different from
// the display price (C) never fill shadow orders: their contra side or price
// level isn't observable, and 88% of C executions on 2025-11-28 were out of
// displayed FIFO order. C still shrinks the queue ahead of us.
// A crossing add fills us only if no real order is still ahead of us
// (kQueue / kTradeThrough): otherwise those would have traded first, and since
// the incoming order rested, the market wasn't matching (locked book, auction).
// No fills of any kind while the symbol is not in continuous trading ('T'
// from 'H' messages); orders arriving then rest (IOC remainders are cancelled).
// Queue model assumption: an Order Replace (U) loses time priority. The spec
// doesn't say; on 2025-11-28 this hypothesis gave the fewest FIFO violations
// of three tested (results/raw/m4b-fifo/fifo_check.txt).
//
// Aggressive orders: on arrival, a marketable shadow order takes displayed
// liquidity level by level, order by order, up to its limit. Shares taken
// from each real order are remembered so later shadow orders can't take them
// again; the record is cleared when that real order leaves the book. A Day
// remainder rests (ahead of nobody: it is now the best price); an IOC
// remainder is cancelled.
//
// Self-match prevention: an incoming shadow order that would cross one of the
// strategy's own resting shadow orders is cancelled ("cancel newest", as in
// the matching engine), counted in self_cross_cancelled.
//
// Not modelled (limitations): market impact of shadow orders on other
// participants (history is replayed unchanged); hidden/reserve liquidity;
// venues other than Nasdaq; shares we took from a real order with an
// aggressive shadow order are still counted in the queue ahead of a later
// passive shadow order behind that same real order (conservative: such a
// passive order can fill later than it should; only arises when a strategy
// trades through a level and then rests on the same side at that level); the
// reopening auction after a halt (a shadow
// order resting through a halt is not filled by the reopening cross, since
// cross executions are not attributable; it can fill afterwards in continuous
// trading).
#include <algorithm>
#include <cstdint>
#include <memory>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lob/book/fast_book.hpp"
#include "lob/book/top_digest.hpp"
#include "lob/itch/parser.hpp"

namespace lob::sim {

using book::Side;

enum class FillModel : uint8_t { kQueue, kTradeThrough, kTouch };
enum class Tif : uint8_t { kDay, kIOC };
enum class RType : uint8_t { kAck, kFill, kCancelled, kRejected };
enum class FillKind : uint8_t { kNone, kAggressive, kQueue, kTradeThrough, kCrossingAdd };

struct Config {
  uint64_t latency_in_ns = 0;
  uint64_t latency_md_ns = 0;
  FillModel model = FillModel::kQueue;
};

struct SimReport {
  RType type;
  FillKind kind;      // fills only
  uint64_t id;        // shadow order id
  uint16_t locate;
  Side side;
  uint32_t price;     // fill price (fills), order price otherwise
  uint32_t qty;       // fill qty / cancelled qty
  uint32_t leaves;    // remaining after this event
  uint64_t exch_time; // when it happened at the exchange
  uint64_t time;      // when the strategy receives it
  // Fills only: best bid / ask of the real book when the fill happened, before
  // the message that caused it was applied (0 = side empty). Benchmarks the
  // fill for spread paid in the TCA.
  uint32_t quote_bid = 0, quote_ask = 0;
};

class Simulator;

class Strategy {
 public:
  virtual ~Strategy() = default;
  virtual void on_start(Simulator&) {}
  virtual void on_timer(Simulator&, uint64_t /*tag*/) {}
  virtual void on_report(Simulator&, const SimReport&) {}
  virtual void on_end(Simulator&) {}
};

struct SimStats {
  uint64_t orders = 0, cancels_sent = 0, rejects = 0;
  uint64_t fills = 0, filled_shares = 0;
  uint64_t fills_by_kind[5] = {};
  uint64_t shares_by_kind[5] = {};
  // Sanity: an order not ahead of us executed while orders recorded ahead of
  // us still had shares. Real FIFO matching makes this impossible for
  // displayed orders, so it should be ~0; counted to check the model.
  uint64_t behind_exec_while_ahead = 0;
  // Executions at a price different from the order's display price (ITCH 'C').
  // Measured on 2025-11-28: 88% of them are out of displayed FIFO order (they
  // come from crosses and re-priced orders), so they never fill shadow orders;
  // they only shrink the queue ahead of us.
  uint64_t c_execs_ignored_for_fills = 0;
  // An opposite-side order rested at a price crossing ours while real orders
  // were still ahead of us: the market wasn't matching (locked book / auction),
  // so no fill under kQueue / kTradeThrough.
  uint64_t crossing_add_blocked_by_queue = 0;
  // Fills suppressed because the symbol was not in continuous trading ('T').
  uint64_t fills_blocked_halted = 0;
  // Cancels that arrived after the order had already fully filled.
  uint64_t cancel_too_late = 0;
  // Incoming shadow orders cancelled because they would cross one of the
  // strategy's own resting shadow orders (self-match prevention).
  uint64_t self_cross_cancelled = 0;
};

class Simulator {
 public:
  using Book = book::TopDigest<book::OpenVecBook>;

  Simulator(Config cfg, Strategy* strat) : cfg_(cfg), strat_(strat), book_(std::make_unique<Book>()) {}

  // ---------------- strategy API ----------------
  uint64_t now() const { return now_; }
  const Book& book() const { return *book_; }
  // Cumulative executed shares in a symbol so far: displayed (E, C) and hidden (P).
  // Cross trades (Q: opening/closing/halt crosses) are not included.
  uint64_t traded_volume(uint16_t loc) const { return loc < volume_.size() ? volume_[loc] : 0; }
  // Cumulative executed notional (price x shares, ITCH price units) over the
  // same executions: E at the resting order's price, C at its execution price,
  // P at its price. Interval VWAP = d(notional) / d(volume).
  uint64_t traded_notional(uint16_t loc) const { return loc < notional_.size() ? notional_[loc] : 0; }
  const SimStats& stats() const { return stats_; }

  // Best price level on `side` that still has displayed shares the strategy
  // hasn't already taken with its own aggressive orders, and how many.
  // price = 0 if there is none. book() shows the replayed real book, which
  // doesn't know what the strategy took, so a strategy that trades
  // aggressively should read the touch it can actually trade at here.
  struct Avail { uint32_t price = 0; uint64_t shares = 0; };
  Avail available(uint16_t loc, Side side) const {
    const auto& st = book_->stock(loc);
    Avail a;
    auto visit = [&](const book::PLevel& l) {
      if (a.price) return;
      const auto refs = side == Side::kBid ? book_->fifo_of(st.bids, l.price) : book_->fifo_of(st.asks, l.price);
      uint64_t sh = 0;
      for (uint64_t ref : refs) {
        const uint32_t shares = book_->find(ref)->shares;
        auto c = consumed_.find(ref);
        const uint32_t used = c == consumed_.end() ? 0 : c->second;
        sh += shares > used ? shares - used : 0;
      }
      if (sh) a = {l.price, sh};
    };
    if (side == Side::kBid) st.bids.for_each(visit); else st.asks.for_each(visit);
    return a;
  }

  uint64_t send(uint16_t loc, Side side, uint32_t price, uint32_t qty, Tif tif) {
    const uint64_t id = next_id_++;
    ++stats_.orders;
    push(now_ + cfg_.latency_in_ns, Ev::kArrive, id, Order{id, loc, side, price, qty, qty, tif});
    return id;
  }
  void cancel(uint64_t id) {
    ++stats_.cancels_sent;
    push(now_ + cfg_.latency_in_ns, Ev::kCancel, id, Order{});
  }
  void timer(uint64_t at, uint64_t tag) { push(at < now_ ? now_ : at, Ev::kTimer, tag, Order{}); }

  // ---------------- ITCH handler ----------------
  // Every message first advances the simulator clock, then updates the book.
  template <class M>
  void on(const M& m) {
    begin(m.h.timestamp);
    book_->on(m);
    end_msg(m.h.timestamp);
  }
  void on(const itch::AddOrder& m) { add_msg(m.h, m.side, m.shares, m.price, m.order_ref); }
  void on(const itch::AddOrderMpid& m) { add_msg(m.h, m.side, m.shares, m.price, m.order_ref); }
  void on(const itch::OrderExecuted& m) { exec_msg(m, m.order_ref, m.executed_shares, /*may_fill=*/true, 0); }
  void on(const itch::OrderExecutedWithPrice& m) {
    exec_msg(m, m.order_ref, m.executed_shares, /*may_fill=*/false, m.execution_price);
  }
  void on(const itch::OrderCancel& m) { reduce_msg(m, m.order_ref, m.cancelled_shares); }
  void on(const itch::OrderDelete& m) { remove_msg(m, m.order_ref); }
  void on(const itch::OrderReplace& m) { replace_msg(m); }
  // Symbol directory: lets strategies look up a stock locate by symbol.
  void on(const itch::StockDirectory& m) {
    begin(m.h.timestamp);
    book_->on(m);
    std::string sym(m.stock.data(), m.stock.size());
    while (!sym.empty() && sym.back() == ' ') sym.pop_back();
    locates_[sym] = m.h.stock_locate;
    end_msg(m.h.timestamp);
  }
  // Trading state per symbol from 'H' messages ('T' = continuous trading).
  void on(const itch::StockTradingAction& m) {
    begin(m.h.timestamp);
    book_->on(m);
    if (m.h.stock_locate >= state_.size()) state_.resize(size_t{m.h.stock_locate} + 1, '?');
    state_[m.h.stock_locate] = m.trading_state;
    end_msg(m.h.timestamp);
  }
  bool trading(uint16_t loc) const { return loc < state_.size() && state_[loc] == 'T'; }
  // 0 if the symbol hasn't appeared (yet) in the directory messages.
  uint16_t locate_of(const std::string& sym) const {
    auto it = locates_.find(sym);
    return it == locates_.end() ? 0 : it->second;
  }
  void on(const itch::Trade& m) {
    begin(m.h.timestamp);
    book_->on(m);
    vol(m.h.stock_locate) += m.shares;
    notional(m.h.stock_locate) += uint64_t{m.price} * m.shares;
    end_msg(m.h.timestamp);
  }

  // Start / finish a run (call around the replay).
  void start() {
    if (strat_) strat_->on_start(*this);
  }
  void finish() {
    drain(~0ull);
    if (strat_) strat_->on_end(*this);
  }
  uint64_t book_hash() const { return book_->hash; }

 private:
  struct Order {
    uint64_t id = 0;
    uint16_t loc = 0;
    Side side = Side::kBid;
    uint32_t price = 0, qty = 0, leaves = 0;
    Tif tif = Tif::kDay;
  };
  struct Resting {
    Order o;
    uint64_t seq;                         // arrival order among shadow orders
    std::unordered_map<uint64_t, uint32_t> ahead;  // real ref -> shares ahead of us
    uint64_t ahead_shares = 0;
  };
  enum class Ev : uint8_t { kArrive, kCancel, kReport, kTimer };
  struct Event {
    uint64_t time, seq;
    Ev kind;
    uint64_t key;   // order id / timer tag
    Order order;    // for arrivals
    SimReport rep;  // for report deliveries
    bool operator>(const Event& o) const { return time != o.time ? time > o.time : seq > o.seq; }
  };

  void push(uint64_t t, Ev k, uint64_t key, const Order& o, const SimReport& r = SimReport{}) {
    q_.push(Event{t, seq_++, k, key, o, r});
  }
  uint64_t& vol(uint16_t loc) {
    if (loc >= volume_.size()) volume_.resize(size_t{loc} + 1, 0);
    return volume_[loc];
  }
  uint64_t& notional(uint16_t loc) {
    if (loc >= notional_.size()) notional_.resize(size_t{loc} + 1, 0);
    return notional_[loc];
  }

  // Run simulator events strictly before time t (or all, for t = ~0).
  void drain(uint64_t t) {
    while (!q_.empty() && (t == ~0ull ? true : q_.top().time < t)) {
      Event e = q_.top();
      q_.pop();
      now_ = e.time;
      dispatch(e);
    }
  }
  void begin(uint64_t ts) {
    drain(ts);
    if (ts > now_) now_ = ts;
  }
  // Events scheduled at exactly this timestamp run after the message.
  void end_msg(uint64_t ts) { drain(ts + 1); }

  void dispatch(const Event& e) {
    switch (e.kind) {
      case Ev::kArrive: arrive(e.order); break;
      case Ev::kCancel: cancel_at_exchange(e.key); break;
      case Ev::kReport: if (strat_) strat_->on_report(*this, e.rep); break;
      case Ev::kTimer: if (strat_) strat_->on_timer(*this, e.key); break;
    }
  }

  void report(RType t, FillKind k, const Order& o, uint32_t px, uint32_t qty, uint32_t leaves) {
    SimReport r{t, k, o.id, o.loc, o.side, px, qty, leaves, now_, now_ + cfg_.latency_md_ns};
    if (t == RType::kFill) {
      const auto& st = book_->stock(o.loc);
      r.quote_bid = st.bids.empty() ? 0 : st.bids.best().price;
      r.quote_ask = st.asks.empty() ? 0 : st.asks.best().price;
      ++stats_.fills;
      stats_.filled_shares += qty;
      ++stats_.fills_by_kind[static_cast<int>(k)];
      stats_.shares_by_kind[static_cast<int>(k)] += qty;
    }
    if (t == RType::kRejected) ++stats_.rejects;  // includes cancel_too_late
    push(r.time, Ev::kReport, o.id, Order{}, r);
  }

  static bool better(Side s, uint32_t a, uint32_t b) { return s == Side::kBid ? a > b : a < b; }

  // ---- order arrival at the exchange ----
  void arrive(Order o) {
    if (o.qty == 0 || o.price == 0) { report(RType::kRejected, FillKind::kNone, o, o.price, 0, 0); return; }
    report(RType::kAck, FillKind::kNone, o, o.price, 0, o.leaves);
    if (crosses_own(o)) {  // self-match prevention: cancel the incoming order
      ++stats_.self_cross_cancelled;
      report(RType::kCancelled, FillKind::kNone, o, o.price, o.leaves, 0);
      return;
    }
    if (trading(o.loc)) take_liquidity(o);
    if (o.leaves == 0) return;
    if (o.tif == Tif::kIOC) {
      report(RType::kCancelled, FillKind::kNone, o, o.price, o.leaves, 0);
      return;
    }
    rest(o);
  }

  // Would this incoming order trade with one of our own resting shadow orders?
  bool crosses_own(const Order& o) {
    const Side contra = o.side == Side::kBid ? Side::kAsk : Side::kBid;
    for (const Resting* r : ours(o.loc, contra))
      if (o.side == Side::kBid ? r->o.price <= o.price : r->o.price >= o.price) return true;
    return false;
  }

  // Marketable part: take displayed liquidity, best price first, FIFO within a level.
  void take_liquidity(Order& o) {
    const auto& st = book_->stock(o.loc);
    const Side contra = o.side == Side::kBid ? Side::kAsk : Side::kBid;
    std::vector<uint32_t> prices;
    auto collect = [&](const book::PLevel& l) { prices.push_back(l.price); };
    if (contra == Side::kAsk) st.asks.for_each(collect); else st.bids.for_each(collect);  // best first
    for (uint32_t px : prices) {
      if (o.leaves == 0) break;
      if (o.side == Side::kBid ? px > o.price : px < o.price) break;  // beyond our limit
      const auto refs = contra == Side::kAsk ? book_->fifo_of(st.asks, px) : book_->fifo_of(st.bids, px);
      for (uint64_t ref : refs) {
        if (o.leaves == 0) break;
        const book::PoolOrder* ro = book_->find(ref);
        uint32_t& used = consumed_[ref];
        const uint32_t avail = ro->shares > used ? ro->shares - used : 0;
        const uint32_t q = avail < o.leaves ? avail : o.leaves;
        if (q == 0) continue;
        used += q;
        o.leaves -= q;
        report(RType::kFill, FillKind::kAggressive, o, px, q, o.leaves);
      }
    }
  }

  void rest(const Order& o) {
    auto r = std::make_unique<Resting>();
    r->o = o;
    r->seq = rest_seq_++;
    const auto& st = book_->stock(o.loc);
    const auto refs = o.side == Side::kBid ? book_->fifo_of(st.bids, o.price) : book_->fifo_of(st.asks, o.price);
    for (uint64_t ref : refs) {
      const uint32_t sh = book_->find(ref)->shares;
      r->ahead[ref] = sh;
      r->ahead_shares += sh;
      watchers_[ref].push_back(o.id);
    }
    by_loc_[o.loc].push_back(o.id);
    resting_[o.id] = std::move(r);
  }

  void cancel_at_exchange(uint64_t id) {
    auto it = resting_.find(id);
    if (it == resting_.end()) {
      Order o{}; o.id = id;
      if (id > 0 && id < next_id_) ++stats_.cancel_too_late;  // order existed: already done
      report(RType::kRejected, FillKind::kNone, o, 0, 0, 0);
      return;
    }
    const Order o = it->second->o;
    report(RType::kCancelled, FillKind::kNone, o, o.price, o.leaves, 0);
    drop(id);
  }

  void drop(uint64_t id) {
    auto it = resting_.find(id);
    if (it == resting_.end()) return;
    for (auto& [ref, sh] : it->second->ahead) {
      auto w = watchers_.find(ref);
      if (w == watchers_.end()) continue;
      auto& v = w->second;
      for (size_t i = 0; i < v.size(); ++i) if (v[i] == id) { v[i] = v.back(); v.pop_back(); break; }
      if (v.empty()) watchers_.erase(w);
    }
    auto& ids = by_loc_[it->second->o.loc];
    for (size_t i = 0; i < ids.size(); ++i) if (ids[i] == id) { ids.erase(ids.begin() + static_cast<long>(i)); break; }
    resting_.erase(it);
  }

  // Shadow orders resting on (loc, side), best priority first.
  std::vector<Resting*> ours(uint16_t loc, Side side) {
    std::vector<Resting*> v;
    auto it = by_loc_.find(loc);
    if (it == by_loc_.end()) return v;
    for (uint64_t id : it->second) {
      Resting* r = resting_[id].get();
      if (r->o.side == side) v.push_back(r);
    }
    std::sort(v.begin(), v.end(), [](const Resting* a, const Resting* b) {
      if (a->o.price != b->o.price) return better(a->o.side, a->o.price, b->o.price);
      return a->seq < b->seq;
    });
    return v;
  }

  void fill_resting(Resting* r, uint32_t q, uint32_t px, FillKind k) {
    r->o.leaves -= q;
    report(RType::kFill, k, r->o, px, q, r->o.leaves);
    if (r->o.leaves == 0) drop(r->o.id);
  }

  // A real order on our queue path shrank by `q` shares (cancel/exec/replace).
  void shrink_ahead(uint64_t ref, uint32_t q, bool removed) {
    auto w = watchers_.find(ref);
    if (w == watchers_.end()) return;
    const std::vector<uint64_t> ids = w->second;
    for (uint64_t id : ids) {
      Resting* r = resting_[id].get();
      auto a = r->ahead.find(ref);
      if (a == r->ahead.end()) continue;
      const uint32_t d = removed ? a->second : (q < a->second ? q : a->second);
      a->second -= d;
      r->ahead_shares -= d;
      if (a->second == 0) r->ahead.erase(a);
    }
    if (removed) watchers_.erase(ref);
  }

  // Real order `ref` (side s, price px) executed q shares; exec_px is the
  // execution price for C messages (0 = at the order's display price).
  template <class M>
  void exec_msg(const M& m, uint64_t ref, uint32_t q, bool may_fill, uint32_t exec_px) {
    begin(m.h.timestamp);
    const book::PoolOrder* ro = book_->find(ref);
    const bool known = ro != nullptr;
    const Side s = known ? ro->side : Side::kBid;
    const uint32_t px = known ? ro->price : 0;
    const uint32_t before = known ? ro->shares : 0;
    const uint16_t loc = m.h.stock_locate;
    if (known && active(loc)) {
      if (!may_fill) ++stats_.c_execs_ignored_for_fills;
      else if (!trading(loc)) ++stats_.fills_blocked_halted;
      else redirect(loc, s, px, ref, q);
    }
    if (known) shrink_ahead(ref, q, q >= before);
    book_->on(m);
    vol(loc) += q;
    if (known || exec_px) notional(loc) += uint64_t{exec_px ? exec_px : px} * q;
    if (known) settle_consumed(ref);
    end_msg(m.h.timestamp);
  }

  // Would this execution have hit one of our resting orders first?
  void redirect(uint16_t loc, Side s, uint32_t px, uint64_t ref, uint32_t q) {
    uint32_t budget = q;
    for (Resting* r : ours(loc, s)) {
      if (budget == 0) break;
      const bool worse_px = better(s, r->o.price, px);  // trade happened at a worse price than ours
      const bool same_px = r->o.price == px;
      if (!worse_px && !same_px) continue;
      const bool ref_ahead = r->ahead.count(ref) != 0;
      bool hit = false;
      FillKind kind = FillKind::kQueue;
      switch (cfg_.model) {
        case FillModel::kTradeThrough: hit = worse_px; kind = FillKind::kTradeThrough; break;
        case FillModel::kTouch: hit = true; kind = worse_px ? FillKind::kTradeThrough : FillKind::kQueue; break;
        case FillModel::kQueue:
          if (worse_px) { hit = true; kind = FillKind::kTradeThrough; }
          else if (!ref_ahead) {
            hit = true;
            if (r->ahead_shares > 0) ++stats_.behind_exec_while_ahead;
          }
          break;
      }
      if (!hit) continue;
      const uint32_t f = budget < r->o.leaves ? budget : r->o.leaves;
      budget -= f;
      fill_resting(r, f, r->o.price, kind);
    }
  }

  template <class M>
  void reduce_msg(const M& m, uint64_t ref, uint32_t q) {
    begin(m.h.timestamp);
    const book::PoolOrder* ro = book_->find(ref);
    const uint32_t before = ro ? ro->shares : 0;
    if (ro) shrink_ahead(ref, q, q >= before);
    book_->on(m);
    if (ro) settle_consumed(ref);
    end_msg(m.h.timestamp);
  }

  template <class M>
  void remove_msg(const M& m, uint64_t ref) {
    begin(m.h.timestamp);
    if (book_->find(ref)) shrink_ahead(ref, 0, true);
    book_->on(m);
    consumed_.erase(ref);
    end_msg(m.h.timestamp);
  }

  // After a real order changed: forget consumption if it's gone, clamp otherwise.
  void settle_consumed(uint64_t ref) {
    auto c = consumed_.find(ref);
    if (c == consumed_.end()) return;
    const book::PoolOrder* ro = book_->find(ref);
    if (!ro) consumed_.erase(c);
    else if (c->second > ro->shares) c->second = ro->shares;
  }

  // A real order arriving on the opposite side at a price that crosses a
  // resting shadow order would have traded with it first. Returns shares filled.
  uint32_t cross_fill(uint16_t loc, Side real, uint32_t px, uint32_t shares) {
    if (!active(loc)) return 0;
    if (!trading(loc)) { ++stats_.fills_blocked_halted; return 0; }
    const Side ours_side = real == Side::kBid ? Side::kAsk : Side::kBid;
    uint32_t budget = shares, taken = 0;
    for (Resting* r : ours(loc, ours_side)) {
      if (budget == 0) break;
      // crosses: a real bid at px >= our ask, or a real ask at px <= our bid
      const bool strict = real == Side::kBid ? px > r->o.price : px < r->o.price;
      const bool touch = px == r->o.price;
      if (!(strict || (touch && cfg_.model != FillModel::kTradeThrough))) continue;
      // Real orders still ahead of us at our price would have traded first;
      // since the incoming order rested instead, the market wasn't matching.
      if (cfg_.model != FillModel::kTouch && r->ahead_shares > 0) {
        ++stats_.crossing_add_blocked_by_queue;
        continue;
      }
      const uint32_t f = budget < r->o.leaves ? budget : r->o.leaves;
      budget -= f;
      taken += f;
      fill_resting(r, f, r->o.price, FillKind::kCrossingAdd);
    }
    return taken;
  }

  // Replace: the original leaves the queue (exactly like a delete for anyone
  // behind it), and the new order arrives like an add, possibly crossing us.
  void replace_msg(const itch::OrderReplace& m) {
    begin(m.h.timestamp);
    const book::PoolOrder* ro = book_->find(m.original_order_ref);
    uint32_t taken = 0;
    if (ro) {
      const Side side = ro->side;
      shrink_ahead(m.original_order_ref, 0, true);
      taken = cross_fill(m.h.stock_locate, side, m.price, m.shares);
    }
    book_->on(m);
    consumed_.erase(m.original_order_ref);
    if (taken) consumed_[m.new_order_ref] += taken;
    settle_consumed(m.new_order_ref);
    end_msg(m.h.timestamp);
  }

  void add_msg(const itch::Header& h, char side_ch, uint32_t shares, uint32_t px, uint64_t ref) {
    begin(h.timestamp);
    uint32_t taken = 0;
    if (side_ch == 'B' || side_ch == 'S')
      taken = cross_fill(h.stock_locate, side_ch == 'B' ? Side::kBid : Side::kAsk, px, shares);
    if (h.type == 'A') {
      itch::AddOrder m{h, ref, side_ch, shares, {}, px};
      book_->on(m);
    } else {
      itch::AddOrderMpid m{h, ref, side_ch, shares, {}, px, {}};
      book_->on(m);
    }
    if (taken) consumed_[ref] += taken;  // those shares traded with us; don't let us take them again
    settle_consumed(ref);
    end_msg(h.timestamp);
  }

  bool active(uint16_t loc) const {
    auto it = by_loc_.find(loc);
    return it != by_loc_.end() && !it->second.empty();
  }

  Config cfg_;
  Strategy* strat_;
  std::unique_ptr<Book> book_;
  uint64_t now_ = 0, seq_ = 0, rest_seq_ = 0, next_id_ = 1;
  std::priority_queue<Event, std::vector<Event>, std::greater<Event>> q_;
  std::unordered_map<uint64_t, std::unique_ptr<Resting>> resting_;
  std::unordered_map<uint64_t, std::vector<uint64_t>> watchers_;  // real ref -> shadow ids with it ahead
  std::unordered_map<uint16_t, std::vector<uint64_t>> by_loc_;    // locate -> resting shadow ids
  std::unordered_map<uint64_t, uint32_t> consumed_;               // real ref -> shares taken by us
  std::vector<uint64_t> volume_, notional_;
  std::unordered_map<std::string, uint16_t> locates_;
  std::vector<char> state_;
  SimStats stats_;
};

}  // namespace lob::sim
